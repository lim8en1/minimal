#include "minimal/startup/config_migration.hpp"
#include "minimal/startup/command_body_migration.hpp"
#include "minimal/startup/preset_plugins_migration.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <utility>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include "minimal/agent/agent_preset_frontmatter.hpp"
#include "minimal/agent/agent_preset_registry.hpp"
#include "minimal/agent/preset_policy.hpp"
#include "minimal/common/atomic_write.hpp"
#include "minimal/common/clock.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/model_ref.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/policy.hpp"
#include "minimal/common/read_file.hpp"
#include "minimal/config/frontmatter.hpp"
#include "minimal/config/project_dirs.hpp"
#include "minimal/tools/permission_spec.hpp"

namespace minimal::startup {
namespace {

using tools::PermissionMode;
using Json = nlohmann::ordered_json;

constexpr const char* kBackupSuffix = ".pre-migrate";

// A preset an earlier half rewrote, as it loads: those halves write the
// shape before the one plugins map, which the last step converts -- so the
// check converts it first (in memory), then parses. `owners` places its
// tools; the bundled table when the half has no loaded plugins to ask.
agent::AgentPresetFrontmatter LoadsAsMigrated(const std::string& text,
                                              const PresetPluginOwners& owners = PresetPluginOwners()) {
    std::vector<std::string> ignored;
    const auto converted = MigratePresetPluginsText(text, "", owners, ignored);
    return agent::ParseAgentPresetFrontmatter(
        config::parse_frontmatter_markdown(converted ? *converted : text));
}
// The plugin spawn_subagent belongs to (it was core's own tool before).
constexpr const char* kSubagentsPlugin = "subagents";
constexpr const char* kSpawnTool = "spawn_subagent";

// The removed secret:opencode-compat:<name> namespace -- opencode's own
// credential store, read per use -- is refused at bind now. A reference to it
// becomes one to the operator's store, secret:<name>; the value never was in
// a minimal file, so it is not carried, and each rewrite is noted with the
// command that stores it.
constexpr std::string_view kOpencodeSecretPrefix = "secret:opencode-compat:";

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

// --- Tools a release split -----------------------------------------------------

// 1.2: one tool, one operation. Each old name maps to the tools that took
// over its operations -- itself among them when the split kept the name.
// Pre-2.0, so no alias: a preset or a permission rule naming the old tool is
// carried over to the new ones.
struct ToolSplit {
    std::string_view from;
    std::vector<std::string_view> to;
};

const std::vector<ToolSplit>& ToolSplits() {
    static const std::vector<ToolSplit> kSplits = {
        {"checklist", {"checklist_set", "checklist_update", "checklist_view"}},
        {"wait_tasks", {"wait_tasks", "wait_task"}},
        {"python_output", {"python_tasks", "python_output"}},
        {"python_interrupt", {"python_interrupt", "python_restart"}},
        {"grep", {"grep", "grep_files"}},
    };
    return kSplits;
}

// The tools `name` is now: itself unless a split replaced it.
std::vector<std::string> SplitNames(std::string_view name) {
    for (const auto& split : ToolSplits()) {
        if (split.from == name) return {split.to.begin(), split.to.end()};
    }
    return {std::string(name)};
}

// The name `tool` had before a split: the key the old rules use.
std::string_view OldNameOf(std::string_view tool) {
    for (const auto& split : ToolSplits()) {
        if (std::find(split.to.begin(), split.to.end(), tool) != split.to.end()) return split.from;
    }
    return tool;
}

// By the tool's name now or before a split.
const OldTool* FindOld(std::string_view name) {
    const std::string_view old = OldNameOf(name);
    for (const auto& tool : kOldTools) {
        if (tool.name == old) return &tool;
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
    // The old rules name a split tool by its old name.
    const std::string old_name(OldNameOf(tool));
    const auto find = [&](const OldLayer& layer) -> std::optional<PermissionMode> {
        auto it = layer.per_tool.find(tool);
        if (it == layer.per_tool.end()) it = layer.per_tool.find(old_name);
        return it == layer.per_tool.end() ? std::nullopt : std::optional(it->second);
    };
    const auto patterns_of = [&](const OldLayer& layer) -> const std::vector<Rule>* {
        auto it = layer.patterns.find(tool);
        if (it == layer.patterns.end()) it = layer.patterns.find(old_name);
        return it == layer.patterns.end() ? nullptr : &it->second;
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
    if (const auto* rules = patterns_of(global)) patterns = *rules;
    if (preset != nullptr) {
        if (const auto* rules = patterns_of(*preset)) MergeRules(patterns, *rules);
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

// An old mode the engine honoured or refused: a typo throws (the caller
// reports it and migrates no permissions) rather than vanish, which would
// retire permissions.json with the rule it held gone.
PermissionMode OldMode(const Json& value, const std::string& where) {
    if (value.is_string()) {
        if (auto mode = tools::mode_from_name(value.get<std::string>())) return *mode;
    }
    throw std::runtime_error(where + ": must be \"allow\", \"ask\" or \"deny\"");
}

std::optional<PermissionMode> JsonMode(const Json& slice, const char* key) {
    if (!slice.is_object() || !slice.contains(key)) return {};
    return OldMode(slice.at(key), key);
}

std::map<std::string, PermissionMode> JsonModeMap(const Json& slice, const char* key) {
    std::map<std::string, PermissionMode> out;
    if (!slice.is_object() || !slice.contains(key)) return out;
    if (!slice.at(key).is_object()) {
        throw std::runtime_error(std::string(key) + ": must be an object of modes");
    }
    for (const auto& [name, value] : slice.at(key).items()) {
        out[name] = OldMode(value, std::string(key) + "." + name);
    }
    return out;
}

Json ModeMapJson(const std::map<std::string, PermissionMode>& map) {
    Json out = Json::object();
    for (const auto& [name, mode] : map) out[name] = Name(mode);
    return out;
}

// Whether a layer overrides either web tool (the operator's needs a tools-web
// slice then, to carry WebBase's cap), and the stricter answer if so.
std::optional<PermissionMode> WebOverride(const OldLayer& layer) {
    std::optional<PermissionMode> out;
    for (const char* tool : {"web_fetch", "web_search"}) {
        if (const auto it = layer.per_tool.find(tool); it != layer.per_tool.end()) {
            out = out ? tools::most_restrictive(*out, it->second) : it->second;
        }
    }
    return out;
}

// One web tool's answer under the old rules -- its per_tool override, else
// read_only, a preset's layer before the operator's, as the category engine
// resolved them -- and, for a note, what gave it.
struct WebAnswer {
    PermissionMode mode;
    std::string source;
};
WebAnswer WebToolAnswer(const std::string& tool, const OldLayer* preset, const OldLayer& global) {
    // Said from where the rule being noted sits: the operator's own rules
    // need no file name in a note about permissions.json.
    const std::string operators = preset != nullptr ? "permissions.json's " : "";
    if (preset != nullptr && preset->per_tool.count(tool)) {
        return {preset->per_tool.at(tool), "the rule on " + tool};
    }
    if (preset != nullptr && preset->read_only) {
        // ResolveOld's rule: a preset's category answer meets the operator's
        // per-tool override, and the stricter stands.
        if (const auto it = global.per_tool.find(tool);
            it != global.per_tool.end() &&
            tools::most_restrictive(*preset->read_only, it->second) != *preset->read_only) {
            return {it->second, operators + "rule on " + tool};
        }
        return {*preset->read_only, "the preset's read_only"};
    }
    if (const auto it = global.per_tool.find(tool); it != global.per_tool.end()) {
        return {it->second, operators.empty() ? "the rule on " + tool : operators + "rule on " + tool};
    }
    return {global.read_only.value_or(PermissionMode::AlwaysAllow),
            operators.empty() ? std::string("read_only") : operators + "read_only"};
}

// The cap the old rules put on the web tools, which now share tools-web's
// host rules: each tool's own answer (WebToolAnswer), and the stricter of the
// two caps both.
PermissionMode WebBase(const OldLayer* preset, const OldLayer& global) {
    return tools::most_restrictive(WebToolAnswer("web_fetch", preset, global).mode,
                                   WebToolAnswer("web_search", preset, global).mode);
}

// The operator's tools-web slice: its old `plugins.tools-web`, with the
// `network` chain as the default an unmatched host used to fall to, and the
// read_only cap folded into every rule.
Json OperatorWebSlice(const Json& old_slice, const OldLayer& global) {
    const PermissionMode base = WebBase(nullptr, global);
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
    const PermissionMode base = WebBase(&preset, global);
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

Json ParseJsonText(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos ? Json::object()
                                                                    : Json::parse(text);
}

Json ReadJson(const std::filesystem::path& path) { return ParseJsonText(ReadText(path)); }

// A file as an earlier half of this run left it: its report entry (under
// dry_run the only copy of that rewrite), else what is on disk.
Json ReadPendingJson(const MigrationReport& report, const std::filesystem::path& path) {
    const auto pending = std::find_if(report.files.begin(), report.files.end(),
                                      [&](const auto& file) { return file.first == path; });
    return pending != report.files.end() ? ParseJsonText(pending->second) : ReadJson(path);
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

// Atomic (common::write_file): an interrupted run leaves either the old file
// or the new one, never a truncated one. An existing file keeps its mode -- a
// 0600 providers.json holding literal keys must not come out 0644 -- and a
// new one is created owner-only, since what this writes may hold keys too.
void WriteText(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    const auto outcome = common::write_file(
        path, text, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    if (!outcome.ok) throw std::runtime_error("cannot write " + path.string() + ": " + outcome.error);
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

// A per-tool rule the new layout cannot hold as written, said: one naming no
// loaded plugin's tool, one on a web tool (both now share the stricter
// answer, WebBase), and one on a tool whose plugin takes its own keys
// rather than per-tool modes (skills, sdk-tools...). MCP names and the tools
// a standard spec governs are carried over elsewhere.
// `preset` is the rule's preset layer (null for the operator's own): a web
// rule is said against the cap actually written (WebBase), naming what set it
// -- the sibling's rule, a read_only, the operator's rule under a preset --
// since only the stricter answer carries over.
void NoteOverride(const std::string& where, const std::string& what, const std::string& tool,
                  PermissionMode mode, const OldLayer* preset, const OldLayer& global,
                  const tools::PermissionModelRegistry& models, std::vector<std::string>& notes) {
    if (IsMcpName(tool)) return;
    const std::string rule = where + ": " + what + tool + "=" + Name(mode);
    const auto owner = models.OwnerOfTool(tool);
    if (IsWebTool(tool)) {
        const std::string other = tool == "web_fetch" ? "web_search" : "web_fetch";
        const WebAnswer sibling = WebToolAnswer(other, preset, global);
        if (tools::most_restrictive(mode, sibling.mode) != mode) {
            notes.push_back(rule + " was not carried over: " + sibling.source +
                            " is stricter, and it now caps both web tools -- they share "
                            "tools-web's host rules");
        } else if (mode == PermissionMode::AlwaysAllow) {
            notes.push_back(rule + " was not carried over: it narrows nothing, and the web "
                                   "tools now share tools-web's host rules");
        } else {
            notes.push_back(rule + " now caps both web_fetch and web_search: they share "
                                   "tools-web's host rules");
        }
        return;
    }
    if (!owner) {
        if (FindOld(tool) == nullptr) {
            notes.push_back(rule + " names no tool any loaded plugin governs; dropped");
        }
        return;
    }
    const tools::PermissionSpec* spec = models.FindSpec(*owner);
    const bool governed =
        spec != nullptr && std::any_of(spec->tools.begin(), spec->tools.end(),
                                       [&](const auto& entry) { return entry.tool == tool; });
    if (!governed) {
        notes.push_back(rule + " was not carried over -- " + *owner +
                        " takes its own keys (see its README); set it in plugins.d/" + *owner +
                        ".json");
    }
}

// The memory plugin's spec as it stood when `writes_prompt` went: all three
// tools allowed. The plugin refuses a memory.json that still sets the key,
// so on the very config this migrates it is not loaded and registered no
// spec; its tools' old answers are carried over against this one instead.
tools::PermissionSpec FrozenMemorySpec() {
    return {.tools = {{"memory_read", PermissionMode::AlwaysAllow},
                      {"memory_save", PermissionMode::AlwaysAllow},
                      {"memory_forget", PermissionMode::AlwaysAllow}}};
}

// The preset keys of the category model: what the permission migration
// rewrites a preset for.
bool HasPermissionEraKey(const YAML::Node& node) {
    if (!node || !node.IsMap()) return false;
    return node["allowed_tools"] || node["permission_mode"] || node["permission"] ||
           node["plugin_permissions"];
}

// Whether a preset backup is the permission migration's: it rewrites only
// presets holding a permission-era key. The opencode migration backs up
// presets that never had one. Unreadable counts: it cannot be ruled out.
bool PermissionEraPreset(const std::filesystem::path& backup) {
    try {
        const auto parsed = config::parse_frontmatter_markdown(ReadText(backup));
        return HasPermissionEraKey(parsed.frontmatter);
    } catch (const std::exception&) {
        return true;
    }
}

// Whether a plugins.d backup is the opencode half's: it rewrites a plugin's
// file only for its secret:opencode-compat references, which the backup then
// still holds. Unreadable: it cannot be ruled out, so it is not.
bool OpencodeHalfBackup(const std::filesystem::path& backup) {
    try {
        return ReadText(backup).find(kOpencodeSecretPrefix) != std::string::npos;
    } catch (const std::exception&) {
        return false;
    }
}

std::optional<std::string> MigrateToolShapesJson(const std::string& plugin, const Json& original,
                                                 const std::string& file,
                                                 std::vector<std::string>& notes);

// A plugins.d backup the tool-shape half wrote: its contents are what that
// half rewrites. It says nothing about the permission migration.
bool ToolShapeBackup(const std::filesystem::path& backup) {
    try {
        const std::string name = backup.filename().string();
        const std::string plugin = name.substr(0, name.find('.'));
        std::vector<std::string> notes;
        return MigrateToolShapesJson(plugin, Json::parse(ReadText(backup)), name, notes)
            .has_value();
    } catch (const std::exception&) {
        return false;
    }
}

// Whether an earlier --migrate-config run rewrote this config dir for the
// permission model: it leaves a backup of every file it rewrote (Backup),
// permissions.json's included. Not tools-web.json's: the search migration
// backs that file up on a config the permission migration never touched. Nor
// one the opencode migration made: a preset's without a permission-era key
// (PermissionEraPreset), a plugin file's holding its secret references
// (OpencodeHalfBackup), or the tool-shape half's (ToolShapeBackup).
bool MigratedBefore(const std::filesystem::path& config_dir) {
    std::error_code ec;
    if (std::filesystem::exists(config_dir / ("permissions.json" + std::string(kBackupSuffix)), ec)) {
        return true;
    }
    const std::string web_backup = "tools-web.json" + std::string(kBackupSuffix);
    for (const char* dir : {"agents", "plugins.d"}) {
        for (auto it = std::filesystem::directory_iterator(config_dir / dir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
            if (it->path().extension() != kBackupSuffix || it->path().filename() == web_backup) {
                continue;
            }
            if (std::string_view(dir) == "agents" && !PermissionEraPreset(it->path())) continue;
            if (std::string_view(dir) == "plugins.d" && OpencodeHalfBackup(it->path())) continue;
            if (std::string_view(dir) == "plugins.d" && ToolShapeBackup(it->path())) continue;
            return true;
        }
    }
    return false;
}

// Whether a preset still holds a permission-era key: an old config the
// permission migration is about to rewrite. It counts as MigratedBefore does
// for its backup -- the backup this run leaves would make the next run see
// an old config, and the two runs would then differ.
bool HoldsPermissionEraPreset(const std::filesystem::path& config_dir) {
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(config_dir / "agents", ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() == ".md" && PermissionEraPreset(it->path())) return true;
    }
    return false;
}

// --- Coming from opencode --------------------------------------------------------
// What the removed opencode compatibility read at run time, carried over once:
// opencode-shaped providers.json entries, settings.json's small_model, the
// presets' top-level request parameters and the commands' opencode syntax.

// opencode substitutes "{env:NAME}" and "{file:path}" anywhere in its config.
// A whole-value "{env:NAME}" is core's "env:NAME"; any other use of either
// form throws -- carried over verbatim it would go out as the key itself.
std::string OpencodeKey(const std::string& key, const std::string& where) {
    constexpr std::string_view kEnvOpen = "{env:";
    if (key.size() > kEnvOpen.size() + 1 && key.rfind(kEnvOpen, 0) == 0 && key.back() == '}' &&
        key.find('}') == key.size() - 1) {
        return "env:" + key.substr(kEnvOpen.size(), key.size() - kEnvOpen.size() - 1);
    }
    if (key.find("{env:") != std::string::npos || key.find("{file:") != std::string::npos) {
        throw std::runtime_error(where + ": options.apiKey uses an opencode substitution with no "
                                 "equivalent here; only a whole-value {env:NAME} carries over "
                                 "(store the key with /secret set and use \"api_key\": "
                                 "\"secret:NAME\")");
    }
    return key;
}

// Rebuilds `object` with each key in `replace` swapped, in its place, for the
// keys of its value (an empty object drops it). Order is what a reader of
// the file sees, so a converted entry reads like the one it came from.
Json ReplaceInPlace(const Json& object, const std::map<std::string, Json>& replace) {
    Json out = Json::object();
    for (const auto& [key, value] : object.items()) {
        const auto it = replace.find(key);
        if (it == replace.end()) {
            out[key] = value;
            continue;
        }
        for (const auto& [new_key, new_value] : it->second.items()) out[new_key] = new_value;
    }
    return out;
}

// One model's opencode keys:
//   limit.context / limit.output -> context_window_tokens / max_tokens
//   options                      -> parameters (native keys win per key)
//   name                         -> dropped (the picker shows the ref id)
// A native field already set wins, as it did at run time; what that drops is
// noted. Returns whether it changed the model.
bool MigrateOpencodeModel(Json& model, const std::string& at, std::vector<std::string>& notes) {
    if (!model.is_object()) return false;
    const auto fail = [&](const std::string& message) -> void {
        throw std::runtime_error(at + ": " + message);
    };
    std::map<std::string, Json> replace;
    if (const auto limit = model.find("limit"); limit != model.end()) {
        if (!limit->is_object()) fail("\"limit\" is not an object");
        Json fields = Json::object();
        for (const auto& [key, value] : limit->items()) {
            const char* native = key == "context" ? "context_window_tokens"
                                 : key == "output" ? "max_tokens"
                                                   : nullptr;
            if (native == nullptr) {
                notes.push_back(at + ": limit." + key + " was dropped -- no such limit here");
                continue;
            }
            if (!value.is_number_integer()) fail("limit." + key + " is not an integer");
            if (model.contains(native)) {
                if (model.at(native) != value) {
                    notes.push_back(at + ": limit." + key + " was dropped -- \"" + native +
                                    "\" is set and always won");
                }
                continue;
            }
            fields[native] = value;
        }
        replace["limit"] = std::move(fields);
    }
    if (const auto options = model.find("options"); options != model.end()) {
        if (!options->is_object()) {
            notes.push_back(at + ": \"options\" was dropped -- not an object, it was never sent");
            replace["options"] = Json::object();
        } else if (const auto parameters = model.find("parameters"); parameters != model.end()) {
            if (!parameters->is_object()) fail("\"parameters\" is not an object");
            Json folded = *options;
            for (const auto& [key, value] : parameters->items()) {
                if (folded.contains(key) && folded.at(key) != value) {
                    notes.push_back(at + ": options." + key + " was dropped -- parameters." +
                                    key + " is set and always won");
                }
                folded[key] = value;
            }
            replace["parameters"] = Json{{"parameters", std::move(folded)}};
            replace["options"] = Json::object();
        } else {
            replace["options"] = Json{{"parameters", *options}};
        }
    }
    if (model.contains("name")) replace["name"] = Json::object();
    if (replace.empty()) return false;
    model = ReplaceInPlace(model, replace);
    return true;
}

// /secret set's rule for a name: non-empty, no ':' and no whitespace.
bool ValidSecretName(const std::string& name) {
    return !name.empty() && std::none_of(name.begin(), name.end(), [](unsigned char c) {
        return c == ':' || std::isspace(c) != 0;
    });
}

// `text` with every character a secret name may not hold replaced by '-'.
std::string SecretNameFrom(const std::string& text) {
    std::string out = text;
    for (char& c : out) {
        if (c == ':' || std::isspace(static_cast<unsigned char>(c)) != 0) c = '-';
    }
    return out;
}

// "host[:port]" of `url`, or "" when it names none.
std::string HostOf(const std::string& url) {
    std::string_view rest = url;
    if (const auto scheme = rest.find("://"); scheme != std::string_view::npos) {
        rest.remove_prefix(scheme + 3);
    }
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (const auto at = rest.rfind('@'); at != std::string_view::npos) rest.remove_prefix(at + 1);
    return std::string(rest);
}

// Rewrites every secret:opencode-compat:<name> string in `value` (an entry, a
// plugin's settings) to secret:<name>, or to secret:<fallback> when <name> is
// no valid secret name. Returns whether it rewrote any.
bool RewriteOpencodeSecretRefs(Json& value, const std::string& where, const std::string& fallback,
                               const std::string& host, std::vector<std::string>& notes) {
    if (value.is_string()) {
        const std::string text = value.get<std::string>();
        if (text.rfind(kOpencodeSecretPrefix, 0) != 0) return false;
        std::string name = text.substr(kOpencodeSecretPrefix.size());
        if (!ValidSecretName(name)) name = fallback;
        value = "secret:" + name;
        notes.push_back(where + ": its key was opencode's -- store it once with /secret set " +
                        name + " <key> --host " + (host.empty() ? "<api host>" : host) +
                        " (the reference is secret:" + name + " now)");
        return true;
    }
    bool changed = false;
    if (value.is_object() || value.is_array()) {
        for (auto& item : value) {
            changed = RewriteOpencodeSecretRefs(item, where, fallback, host, notes) || changed;
        }
    }
    return changed;
}

// opencode's provider block, mapped onto core's -- the mapping the
// opencode-compat plugin applied on every load:
//   npm "@ai-sdk/openai-compatible" -> backend "openai" (another package with
//          no backend throws: the package does not select a wire shape here)
//   options.baseURL / apiKey / headers -> url / api_key / headers, only on an
//          opencode-shaped entry (one with npm, or without core's url): on a
//          core entry "options" is the backend's own
//   name, and each model's opencode keys (MigrateOpencodeModel) -> dropped/mapped
//   secret:opencode-compat:<name>, anywhere in the entry -> secret:<name>
//          (RewriteOpencodeSecretRefs; on a core entry too)
// A native key already set wins, as it did. Returns whether it changed the entry.
bool MigrateOpencodeEntry(Json& entry, const std::string& provider, const std::string& where,
                          std::vector<std::string>& notes) {
    if (!entry.is_object()) return false;
    const auto fail = [&](const std::string& message) -> void {
        throw std::runtime_error(where + ": " + message);
    };
    bool changed = false;
    std::map<std::string, Json> replace;
    if (const auto npm = entry.find("npm"); npm != entry.end()) {
        Json backend = Json::object();
        if (!entry.contains("backend")) {
            if (*npm != "@ai-sdk/openai-compatible") {
                fail("names npm " + npm->dump() + " and no \"backend\"; add one (the npm package "
                     "does not select the wire shape here)");
            }
            backend["backend"] = "openai";
        }
        replace["npm"] = std::move(backend);
    }
    const bool opencode_shaped = entry.contains("npm") || !entry.contains("url");
    if (const auto options = entry.find("options"); opencode_shaped && options != entry.end()) {
        if (!options->is_object()) fail("\"options\" is not an object");
        Json fields = Json::object();
        const auto carry = [&](const std::string& key, const char* native, const Json& value) {
            if (!entry.contains(native)) {
                fields[native] = value;
            } else if (entry.at(native) != value) {
                notes.push_back(where + ": options." + key + " was dropped -- \"" + native +
                                "\" is set and always won");
            }
        };
        for (const auto& [key, value] : options->items()) {
            if (key == "baseURL") {
                if (!value.is_string()) fail("options.baseURL is not a string");
                carry(key, "url", value);
            } else if (key == "apiKey") {
                if (!value.is_string()) fail("options.apiKey is not a string");
                carry(key, "api_key", OpencodeKey(value.get<std::string>(), where));
            } else if (key == "headers") {
                if (!value.is_object()) fail("options.headers is not an object");
                carry(key, "headers", value);
            } else {
                notes.push_back(where + ": options." + key +
                                " was dropped -- opencode's, not a setting here");
            }
        }
        replace["options"] = std::move(fields);
    }
    if (entry.contains("name")) replace["name"] = Json::object();
    if (!replace.empty()) {
        entry = ReplaceInPlace(entry, replace);
        changed = true;
    }
    if (const auto models = entry.find("models"); models != entry.end() && models->is_object()) {
        for (auto& [id, model] : models->items()) {
            changed = MigrateOpencodeModel(model, where + " model '" + id + "'", notes) || changed;
        }
    }
    if (changed) {
        notes.push_back(where + ": converted from opencode's provider shape");
        // opencode kept most keys in its own credential store, which nothing
        // here reads: the entry needs one set the native way.
        if (opencode_shaped && !entry.contains("api_key")) {
            notes.push_back(where + ": has no api_key -- store the key once with /secret set "
                            "<name> <key> --host <api host> and add \"api_key\": "
                            "\"secret:<name>\"");
        }
    }
    const auto url = entry.find("url");
    const std::string host =
        url != entry.end() && url->is_string() ? HostOf(url->get<std::string>()) : "";
    changed = RewriteOpencodeSecretRefs(entry, where, "opencode-" + SecretNameFrom(provider), host,
                                        notes) ||
              changed;
    return changed;
}

// settings.json's top-level small_model (the opencode name) is
// compaction.compaction_model -- in the old `memory` section when the file
// still has that one and no `compaction`, which MigrateSettingsSections then
// renames in place. Throws when both are set to different models.
// nullopt when there is nothing to move.
std::optional<std::string> MigrateSmallModel(const Json& original) {
    if (!original.is_object() || !original.contains("small_model")) return std::nullopt;
    const auto fail = [](const std::string& message) -> void {
        throw std::runtime_error("settings.json: " + message);
    };
    const Json& value = original.at("small_model");
    if (!value.is_string()) fail("small_model is not a string");
    Json doc = original;
    doc.erase("small_model");
    const std::string name =
        doc.contains("memory") && !doc.contains("compaction") ? "memory" : "compaction";
    Json& section = doc[name];
    if (section.is_null()) section = Json::object();
    if (!section.is_object()) fail("\"" + name + "\" is not an object");
    if (const auto it = section.find("compaction_model"); it != section.end()) {
        if (*it != value) {
            fail("small_model and " + name + ".compaction_model name different models; keep one");
        }
    } else {
        section["compaction_model"] = value;
    }
    return JsonText(doc);
}

// The provider parameters an opencode agent file wrote at the top level,
// which presets accepted beside `parameters:`.
constexpr std::string_view kTopLevelParameters[] = {"temperature", "top_p", "reasoningEffort"};

bool IsTopLevelParameter(std::string_view key) {
    return std::find(std::begin(kTopLevelParameters), std::end(kTopLevelParameters), key) !=
           std::end(kTopLevelParameters);
}

// Moves a preset's top-level request parameters under `parameters:`, where
// they would have landed: a `parameters:` key of the same name always won,
// so that value stays and the top-level one is dropped with a note. Returns
// whether it moved anything; throws when `parameters` is not a map.
bool FoldTopLevelParameters(YAML::Node& node, const std::string& file,
                            std::vector<std::string>& notes) {
    if (!node || !node.IsMap()) return false;
    std::vector<std::string> keys;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (IsTopLevelParameter(key)) keys.push_back(key);
    }
    if (keys.empty()) return false;
    // Looked up through a const handle: a non-const operator[] inserts the
    // key it does not find.
    const YAML::Node& lookup = node;
    const YAML::Node parameters = lookup["parameters"];
    if (parameters && !parameters.IsMap()) {
        throw std::runtime_error(file + ": parameters is not a map, so " + keys.front() +
                                 " cannot move under it");
    }
    YAML::Node folded(YAML::NodeType::Map);
    for (const auto& key : keys) {
        if (parameters && parameters[key]) {
            notes.push_back(file + ": top-level " + key + " was dropped -- parameters." + key +
                            " is set and always won");
            continue;
        }
        folded[key] = lookup[key];
        if (key == "reasoningEffort") {
            notes.push_back(file + ": parameters.reasoningEffort is sent as written, as it was; "
                            "an OpenAI-compatible backend reads reasoning_effort");
        }
    }
    if (parameters) {
        for (const auto& entry : parameters) folded[entry.first.as<std::string>()] = entry.second;
    }
    // Rebuilt rather than edited: `parameters` takes the first moved key's
    // place when it was not there yet.
    YAML::Node out(YAML::NodeType::Map);
    bool placed = static_cast<bool>(parameters);
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (key == "parameters") {
            out["parameters"] = folded;
            continue;
        }
        if (IsTopLevelParameter(key)) {
            if (!placed) {
                out["parameters"] = folded;
                placed = true;
            }
            continue;
        }
        out[key] = entry.second;
    }
    node = out;
    return true;
}

// A frontmatter file rewritten from `node` and `body`, and a note when the
// original's frontmatter had comments the emitter does not keep (they stay in
// `original_at`, named in the note). `original_body` is the body as parsed
// from `original`: the new `body` may differ from it (a command's desugared
// one), and only the original's tells where its frontmatter ends.
std::string EmitFrontmatterFile(const YAML::Node& node, const std::string& body,
                                const std::string& original, const std::string& original_body,
                                const std::string& file, const std::string& original_at,
                                std::vector<std::string>& notes) {
    YAML::Emitter emitter;
    emitter << node;
    // Bounded, in case a caller ever passes a body that is not the
    // original's: the whole file is then the head, never a wrapped length.
    const std::string head = original_body.size() <= original.size()
                                 ? original.substr(0, original.size() - original_body.size())
                                 : original;
    if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos) {
        notes.push_back(file + ": its frontmatter comments were not carried over (see " +
                        original_at + ")");
    }
    return "---\n" + std::string(emitter.c_str()) + "\n---\n" + body;
}

// opencode's command syntax, which commands-md desugared at every load:
//   $ARGUMENTS -> {args}, $1..$9 -> {1}..{9}   (whole tokens only)
//   !`cmd`     -> a declared `sh` source {cmdN}, its script desugared too
// Frozen copies of the desugarer, applied once.
std::string DesugarPositionals(const std::string& text) {
    const auto word_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    constexpr std::string_view kArguments = "$ARGUMENTS";
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text.compare(i, kArguments.size(), kArguments) == 0) {
            const std::size_t after = i + kArguments.size();
            if (after >= text.size() || !word_char(text[after])) {
                out += "{args}";
                i = after;
                continue;
            }
        }
        if (text[i] == '$' && i + 1 < text.size() && text[i + 1] >= '1' && text[i + 1] <= '9') {
            const std::size_t after = i + 2;
            if (after >= text.size() || !word_char(text[after])) {
                out += '{';
                out += text[i + 1];
                out += '}';
                i = after;
                continue;
            }
        }
        out += text[i++];
    }
    return out;
}

// A command file in opencode's syntax, rewritten in the native one as it was
// before bodies became templates (TemplateCommandBody takes it from there);
// nullopt when it has none. Only a file with !`cmd` gets its frontmatter
// re-emitted (the sources are declared there); otherwise the frontmatter
// stays byte for byte and only the body changes.
std::optional<std::string> MigrateOpencodeCommand(const std::string& text, const std::string& file,
                                                  const std::string& original_at,
                                                  std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    YAML::Node node = YAML::Clone(parsed.frontmatter);
    // Read through a const handle: a non-const operator[] inserts the key it
    // does not find.
    const YAML::Node& lookup = node;
    if (node && !node.IsNull() && !node.IsMap()) {
        throw std::runtime_error(file + ": the frontmatter is not a map");
    }
    std::set<std::string> taken;
    if (node && node.IsMap()) {
        for (const char* list : {"args", "optional"}) {
            if (const YAML::Node names = lookup[list]; names && names.IsSequence()) {
                for (const auto& name : names) taken.insert(name.as<std::string>());
            }
        }
        if (const YAML::Node sources = lookup["sources"]; sources && sources.IsMap()) {
            for (const auto& source : sources) taken.insert(source.first.as<std::string>());
        }
    }

    std::vector<std::pair<std::string, std::string>> injected;  // name, script
    std::string body;
    int count = 0;
    for (std::size_t i = 0; i < parsed.body.size();) {
        if (parsed.body.compare(i, 2, "!`") == 0) {
            const auto close = parsed.body.find('`', i + 2);
            if (close != std::string::npos) {
                std::string name;
                do {
                    name = "cmd" + std::to_string(++count);
                } while (taken.count(name) != 0);
                taken.insert(name);
                injected.emplace_back(name,
                                      DesugarPositionals(parsed.body.substr(i + 2, close - i - 2)));
                body += "{" + name + "}";
                i = close + 1;
                continue;
            }
        }
        body += parsed.body[i++];
    }
    body = DesugarPositionals(body);
    // `subtask: true` asked opencode to run the command as a subagent, which
    // never happened here; `subtask: false` asked nothing and stays.
    const bool subtask = node && node.IsMap() && lookup["subtask"] &&
                         lookup["subtask"].IsScalar() &&
                         lookup["subtask"].as<std::string>() == "true";
    if (body == parsed.body && !subtask) return std::nullopt;

    if (injected.empty() && !subtask) {
        return text.substr(0, text.size() - parsed.body.size()) + body;
    }
    if (!node || !node.IsMap()) node = YAML::Node(YAML::NodeType::Map);
    if (subtask) {
        node.remove("subtask");
        notes.push_back(file + ": subtask was dropped -- it never ran as a subagent here");
    }
    if (!injected.empty()) {
        YAML::Node sources = lookup["sources"] ? YAML::Clone(lookup["sources"])
                                               : YAML::Node(YAML::NodeType::Map);
        if (!sources.IsMap()) throw std::runtime_error(file + ": sources is not a map");
        for (const auto& [name, script] : injected) sources[name]["sh"] = script;
        node["sources"] = sources;
    }
    return EmitFrontmatterFile(node, body, text, parsed.body, file, original_at, notes);
}

// A command file in today's syntax: opencode's converted, then its sources
// and its body in the old placeholder syntax rewritten as templates. nullopt
// when none applies.
std::optional<std::string> MigrateCommandText(const std::string& text, const std::string& file,
                                              const std::string& original_at,
                                              std::vector<std::string>& notes) {
    std::optional<std::string> out = MigrateOpencodeCommand(text, file, original_at, notes);
    if (auto sourced = TemplateCommandSources(out.value_or(text), file, original_at, notes)) {
        out = std::move(sourced);
    }
    if (auto templated = TemplateCommandBody(out.value_or(text), file)) out = std::move(templated);
    return out;
}

// The keys commands-md reads in a command's frontmatter and in a source
// (commands_md_parse.cpp kCommandKeys / kSourceKeys; the tests hold both to
// the same files). Any other key makes the command fail to load.
constexpr std::array<std::string_view, 6> kCommandFrontmatterKeys = {
    "description", "args", "optional", "model", "agent", "sources"};
constexpr std::array<std::string_view, 4> kCommandSourceKeys = {"run", "output", "timeout",
                                                                "output_cap"};

// What to do about a key commands-md does not read: Claude Code's and
// opencode's own keys get their answer here, any other the list it reads.
std::string UnknownCommandKeyAdvice(const std::string& key) {
    if (key == "allowed-tools") {
        return "a command grants no tools here: its turn runs under the session preset's "
               "permissions";
    }
    if (key == "argument-hint") return "declare the arguments as args: [...] and optional: [...]";
    if (key == "disable-model-invocation") return "a model never runs a command here";
    if (key == "subtask") return "opencode's subtask has no effect here";
    std::string known;
    for (const auto name : kCommandFrontmatterKeys) {
        known += (known.empty() ? "" : ", ") + std::string(name);
    }
    return "commands read " + known;
}

// A note per key in `text`'s frontmatter (and its sources') that commands-md
// does not read, which makes the command fail to load. Reported, never
// rewritten: whether the setting is wanted is the author's call. `suffix`
// follows each note (a project file's "(project files are not rewritten)").
// A config-dir command file's `sh:` the rewrite left -- beside a `run:`, or
// not one string: it never loaded as either form.
void NoteLeftScripts(const std::string& text, const std::string& file,
                     std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    const YAML::Node& node = parsed.frontmatter;
    const YAML::Node sources = node && node.IsMap() ? node["sources"] : YAML::Node();
    if (!sources || !sources.IsMap()) return;
    for (const auto& source : sources) {
        if (!source.second.IsMap() || !source.second["sh"]) continue;
        const std::string name =
            source.first.IsScalar() ? source.first.Scalar() : YAML::Dump(source.first);
        notes.push_back(file + ": source '" + name + "' key 'sh' is no longer read and the "
                        "command does not load; write the script as run: [\"/bin/sh\", \"-c\", "
                        "\"<script>\", \"--\", \"{{ name }}\"], where it reads each value after "
                        "\"--\" as \"$1\"..");
    }
}

void NoteUnknownCommandKeys(const std::string& text, const std::string& file,
                            const std::string& suffix, std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    const YAML::Node& node = parsed.frontmatter;
    if (!node || !node.IsMap()) return;
    const auto known = [](const auto& keys, const std::string& key) {
        return std::find(keys.begin(), keys.end(), key) != keys.end();
    };
    // A key as written: a non-scalar one (`? [a, b]`) is unknown too.
    const auto key_text = [](const YAML::Node& key) {
        return key.IsScalar() ? key.Scalar() : YAML::Dump(key);
    };
    for (const auto& entry : node) {
        const std::string key = key_text(entry.first);
        if (known(kCommandFrontmatterKeys, key)) continue;
        notes.push_back(file + ": frontmatter key '" + key + "' is not read and the command does "
                        "not load; remove it (" + UnknownCommandKeyAdvice(key) + ")" + suffix);
    }
    const YAML::Node sources = node["sources"];
    if (!sources || !sources.IsMap()) return;
    for (const auto& source : sources) {
        if (!source.second.IsMap()) continue;
        for (const auto& entry : source.second) {
            const std::string key = key_text(entry.first);
            // A script is the old syntax: rewritten, or said as such
            // (NoteLeftScripts, the project pass).
            if (known(kCommandSourceKeys, key) || key == "sh") continue;
            std::string list;
            for (const auto name : kCommandSourceKeys) {
                list += (list.empty() ? "" : ", ") + std::string(name);
            }
            notes.push_back(file + ": source '" + key_text(source.first) + "' key '" +
                            key + "' is not read and the command does not load; remove it (a "
                            "source reads " + list + ")" + suffix);
        }
    }
}

bool MoveAllowedSubagents(YAML::Node& node, const std::string& file,
                          std::vector<std::string>& notes);

// A preset with its top-level parameters moved under `parameters:`; nullopt
// when it has none. Throws when the result would not load.
std::optional<std::string> MigratePresetText(const std::string& text, const std::string& file,
                                             const std::string& original_at,
                                             std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    // A preset still holding a permission-era key is the permission half's:
    // it moves these parameters as part of its own rewrite, and when that
    // rewrite failed it has already said why -- a second error here would
    // only restate it.
    if (HasPermissionEraKey(parsed.frontmatter)) return std::nullopt;
    YAML::Node node = YAML::Clone(parsed.frontmatter);
    // With the subagents half's move in the same rewrite: each check below
    // parses the preset as it now loads, where the other's old key is an
    // error too.
    const bool folded = FoldTopLevelParameters(node, file, notes);
    if (!folded) return std::nullopt;
    MoveAllowedSubagents(node, file, notes);
    std::string migrated = EmitFrontmatterFile(node, parsed.body, text, parsed.body, file, original_at, notes);
    (void)LoadsAsMigrated(migrated);
    return migrated;
}

// Rewrites `path` after the permission half, which may have rewritten it
// already (under dry_run only in the report): `rewrite` gets what that half
// wrote, and the report keeps one entry per file, holding what it ends up
// as. `rewrite` returns nullopt for nothing to do and throws to refuse; its
// notes join the report only with the file they describe. `earlier` names
// whose rewrite a refusal leaves in place, for its error.
void RewriteAfterPermissions(
    const std::filesystem::path& path, const std::string& label,
    const std::function<std::optional<std::string>(const std::string&, std::vector<std::string>&)>&
        rewrite,
    bool dry_run, MigrationReport& report,
    std::string_view earlier = "the permission migration's rewrite") {
    const auto pending = std::find_if(report.files.begin(), report.files.end(),
                                      [&](const auto& file) { return file.first == path; });
    try {
        const std::string text = pending != report.files.end() ? pending->second : ReadText(path);
        std::vector<std::string> notes;
        const auto migrated = rewrite(text, notes);
        if (!migrated) return;
        if (!dry_run) {
            Backup(path);
            WriteText(path, *migrated);
        }
        if (pending != report.files.end()) {
            pending->second = *migrated;
        } else {
            report.files.emplace_back(path, *migrated);
        }
        report.notes.insert(report.notes.end(), notes.begin(), notes.end());
    } catch (const std::exception& e) {
        std::string error = std::string(e.what()) + " -- " + label;
        if (pending == report.files.end()) {
            error += " left unchanged";
        } else {
            error += std::string(dry_run ? " would keep" : " keeps") + " only " +
                     std::string(earlier) + " (the original " +
                     (dry_run ? "would be" : "is") + " saved as " + path.filename().string() +
                     kBackupSuffix + ")";
        }
        report.errors.push_back(error);
    }
}

std::string BackupName(const std::filesystem::path& path) {
    return path.filename().string() + kBackupSuffix;
}

// The files directly in `dir` with `extension`, sorted; none when it is absent.
std::vector<std::filesystem::path> FilesWithExtension(const std::filesystem::path& dir,
                                                      std::string_view extension) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (it->path().extension() == extension) out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::filesystem::path> MarkdownFiles(const std::filesystem::path& dir) {
    return FilesWithExtension(dir, ".md");
}

// What a project holds in opencode's shape: said, never rewritten -- a
// project's files are its repository's, not the operator's config.
void NoteOpencodeProjectFiles(const std::filesystem::path& project_root,
                              std::vector<std::string>& notes) {
    if (project_root.empty()) return;
    // Named: dirs() is a reference into it, and a temporary would be gone
    // before the loop body runs.
    const config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        const auto local = common::ProjectLocalDir(dir);
        const auto opencode_commands = dir / ".opencode" / "commands";
        if (!MarkdownFiles(opencode_commands).empty()) {
            notes.push_back(opencode_commands.string() + ": opencode's command directory is no "
                            "longer read; move its files to " + (local / "commands").string() +
                            " and write {{ args }}, {{ positional.0 }}.. and declared sources "
                            "for $ARGUMENTS, $1.. and !`cmd` (project files are not rewritten)");
        }
        for (const auto& path : MarkdownFiles(local / "commands")) {
            try {
                std::vector<std::string> ignored;
                const std::string text = ReadText(path);
                if (MigrateOpencodeCommand(text, path.string(), path.string(), ignored)) {
                    notes.push_back(path.string() + ": uses opencode's command syntax ($ARGUMENTS, "
                                    "$1..$9, !`cmd`, subtask), no longer read; rewrite it by "
                                    "hand (project files are not rewritten)");
                }
                // A rewrite that would not compile is the old syntax all the
                // same: said, like one that would.
                bool old_body = false;
                try {
                    old_body = TemplateCommandBody(text, path.string()).has_value();
                } catch (const std::exception&) {
                    old_body = true;
                }
                if (old_body) {
                    notes.push_back(path.string() + ": its body uses the placeholder syntax "
                                    "bodies had before they were templates ({name}, "
                                    "{output:s.f}, {x|json}), no longer read; rewrite it as a "
                                    "template by hand, e.g. {{ name }} (project files are not "
                                    "rewritten)");
                }
                bool old_sources = false;
                try {
                    std::vector<std::string> ignored;
                    old_sources =
                        TemplateCommandSources(text, path.string(), path.string(), ignored)
                            .has_value();
                } catch (const std::exception&) {
                    old_sources = true;
                }
                if (old_sources) {
                    notes.push_back(path.string() + ": its sources use the syntax before run: "
                                    "entries were templates (a sh: script, {name} in a run: "
                                    "entry), no longer read; rewrite them by hand: a script as "
                                    "run: [\"/bin/sh\", \"-c\", \"<script>\", \"--\", "
                                    "\"{{ name }}\"], where it reads each value after \"--\" as "
                                    "\"$1\"..; an entry's {name} as {{ name }}, one naming an "
                                    "optional argument as {% if name != \"\" %}..{% endif %}, "
                                    "as an entry that renders nothing is left out (project "
                                    "files are not rewritten)");
                }
                NoteUnknownCommandKeys(text, path.string(), " (project files are not rewritten)",
                                       notes);
                NoteCommandFile(text, path.string(), " (project files are not rewritten)", notes);
            } catch (const std::exception&) {
                // Unreadable here is commands-md's to report at load.
            }
        }
        for (const auto& path : MarkdownFiles(local / "agents")) {
            try {
                const auto parsed = config::parse_frontmatter_markdown(ReadText(path));
                const YAML::Node& node = parsed.frontmatter;
                if (!node || !node.IsMap()) continue;
                for (const auto& key : kTopLevelParameters) {
                    if (node[std::string(key)]) {
                        notes.push_back(path.string() + ": top-level " + std::string(key) +
                                        " no longer loads; move it under parameters: (project "
                                        "files are not rewritten)");
                    }
                }
            } catch (const std::exception&) {
                // Unreadable here is the preset registry's to report at load.
            }
        }
    }
}

// settings.json's server lifetime keys the pending-task lifecycle replaced.
// idle_shutdown_seconds (a linger after the last client) becomes
// idle_grace_ms (a grace once nothing holds the server): 0 stays "never
// exit", the old default (5) goes for the new one, any other choice carries
// over as the same span; idle_grace_ms already there wins.
// discovery_warmup_timeout_seconds (the warm-up's budget) goes, the warm-up
// being a pending task; its 0 ("disabled") becomes discovery_warmup: false.
// nullopt when there is nothing to change.
std::optional<std::string> MigrateServerSettings(const Json& original,
                                                 std::vector<std::string>& notes) {
    if (!original.is_object()) return std::nullopt;
    const auto server_it = original.find("server");
    if (server_it == original.end() || !server_it->is_object()) return std::nullopt;
    const Json& old_server = *server_it;
    const bool has_linger = old_server.contains("idle_shutdown_seconds");
    const bool has_budget = old_server.contains("discovery_warmup_timeout_seconds");
    if (!has_linger && !has_budget) return std::nullopt;
    // A span the new key can hold in ms -- what ParseServer accepts for
    // idle_grace_ms, so the rewritten file loads -- or a refusal that leaves
    // the file. A positive JSON integer may be stored either way -- signed
    // when it fits int64, unsigned past it -- so each form is bounded in its
    // own type: one past int64 is refused as too long, never cast, and a
    // signed one above the bound is refused before its millisecond
    // conversion can overflow.
    const auto linger_seconds = [](const Json& value) {
        constexpr std::int64_t kMaxSeconds =
            std::chrono::duration_cast<std::chrono::seconds>(common::kMaxDeadline).count();
        const char* key = "idle_shutdown_seconds";
        if (!value.is_number_integer() ||
            (!value.is_number_unsigned() && value.get<std::int64_t>() < 0)) {
            throw std::runtime_error(std::string("settings.json: server.") + key +
                                     " is not a whole number of seconds");
        }
        const bool too_long =
            value.is_number_unsigned()
                ? value.get<std::uint64_t>() > static_cast<std::uint64_t>(kMaxSeconds)
                : value.get<std::int64_t>() > kMaxSeconds;
        if (too_long) {
            throw std::runtime_error(std::string("settings.json: server.") + key +
                                     " is longer than server.idle_grace_ms can hold (at most " +
                                     std::to_string(kMaxSeconds) + " seconds)");
        }
        return value.get<std::int64_t>();
    };

    Json doc = original;
    Json& server = doc["server"];
    if (has_linger) {
        // The setting's last default, as it shipped -- a fact, not a choice.
        constexpr std::int64_t kOldDefaultLinger = 5;  // NOLINT(readability-magic-numbers)
        if (server.contains("idle_grace_ms")) {
            // The new key wins whatever the old one held: nothing of it is
            // converted, so nothing of it can be refused.
            server.erase("idle_shutdown_seconds");
            notes.push_back("settings.json: server.idle_shutdown_seconds dropped; "
                            "server.idle_grace_ms already says how long an idle server stays");
        } else if (const auto seconds = linger_seconds(server["idle_shutdown_seconds"]);
                   seconds == 0) {
            server.erase("idle_shutdown_seconds");
            server["idle_grace_ms"] = 0;
            notes.push_back("settings.json: server.idle_shutdown_seconds 0 is server.idle_grace_ms 0 "
                            "now: the server still never exits on its own");
        } else if (seconds == kOldDefaultLinger) {
            server.erase("idle_shutdown_seconds");
            notes.push_back("settings.json: server.idle_shutdown_seconds dropped; it held the old "
                            "default, and an idle server now goes after server.idle_grace_ms "
                            "(1000 by default)");
        } else {
            server.erase("idle_shutdown_seconds");
            server["idle_grace_ms"] =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(seconds))
                    .count();
            notes.push_back("settings.json: server.idle_shutdown_seconds " +
                            std::to_string(seconds) + " is server.idle_grace_ms " +
                            server["idle_grace_ms"].dump() + " now");
        }
    }
    if (has_budget) {
        // Only its 0 ("disabled") carries over; any other count is dropped
        // unconverted, so no millisecond bound applies to it -- a value that
        // was never a count is still refused, as the linger's is.
        const Json& budget = server["discovery_warmup_timeout_seconds"];
        if (!budget.is_number_integer() ||
            (!budget.is_number_unsigned() && budget.get<std::int64_t>() < 0)) {
            throw std::runtime_error(
                "settings.json: server.discovery_warmup_timeout_seconds is not a whole number of "
                "seconds");
        }
        const bool disabled = budget == 0;
        server.erase("discovery_warmup_timeout_seconds");
        if (disabled && !server.contains("discovery_warmup")) {
            server["discovery_warmup"] = false;
            notes.push_back("settings.json: server.discovery_warmup_timeout_seconds 0 is "
                            "server.discovery_warmup false now");
        } else {
            notes.push_back("settings.json: server.discovery_warmup_timeout_seconds dropped; the "
                            "warm-up has no budget of its own any more (each catalog's fetch "
                            "timeout bounds it)");
        }
    }
    if (server.empty()) doc.erase("server");
    return JsonText(doc);
}

// settings.json's `memory` section is `compaction`: it held the compaction
// settings, and switching auto-compaction off under "memory" read as
// switching memory off. Its scrollback_page_size goes to `sessions` instead:
// it pages stored transcripts and the session list, which is not compaction.
// The section is renamed in place, so the file reads as it did; a key its
// new section already holds must hold the same value (a comment key: the
// new section's stays), else the file is refused.
// context_contributors.disabled goes: a plugin's sections are turned off by
// disabling the plugin, and core's are not optional. What it named is
// reported, never acted on -- no plugin is disabled for the operator. A
// section left with nothing but comments goes with it.
// nullopt when there is nothing to change.
std::optional<std::string> MigrateSettingsSections(const Json& original,
                                                   std::vector<std::string>& notes) {
    if (!original.is_object()) return std::nullopt;
    const auto fail = [](const std::string& message) -> void {
        throw std::runtime_error("settings.json: " + message);
    };
    const auto is_comment = [](const std::string& key) { return key.starts_with("//"); };
    const auto contributors_it = original.find("context_contributors");
    const bool has_memory = original.contains("memory");
    const bool has_disabled = contributors_it != original.end() &&
                              contributors_it->is_object() && contributors_it->contains("disabled");
    // compaction.estimate_zero_usage, under either name of the section.
    const auto holds_zero_usage = [&original](const char* section) {
        const auto it = original.find(section);
        return it != original.end() && it->is_object() && it->contains("estimate_zero_usage");
    };
    const bool has_zero_usage = holds_zero_usage("compaction") || holds_zero_usage("memory");
    if (!has_memory && !has_disabled && !has_zero_usage) return std::nullopt;

    Json doc = original;
    if (has_memory) {
        const Json& memory = original.at("memory");
        if (!memory.is_object()) fail("\"memory\" is not an object");
        const auto section = [&](const char* name) {
            const Json value = original.contains(name) ? original.at(name) : Json::object();
            if (!value.is_object()) fail(std::string("\"") + name + "\" is not an object");
            return value;
        };
        Json compaction = section("compaction");
        Json sessions = section("sessions");
        bool moved_page_size = false;
        bool moved_compaction = false;
        for (const auto& [key, value] : memory.items()) {
            const bool page_size = key == "scrollback_page_size";
            Json& into = page_size ? sessions : compaction;
            const char* into_name = page_size ? "sessions" : "compaction";
            if (const auto it = into.find(key); it != into.end() && *it != value) {
                // Dropped below whichever it holds: compaction's is reported.
                if (key == "estimate_zero_usage") continue;
                if (!is_comment(key)) {
                    fail("memory." + key + " and " + into_name + "." + key +
                         " hold different values; keep one");
                }
                notes.push_back("settings.json: memory's comment \"" + key + "\" dropped; " +
                                into_name + " has its own");
                continue;
            }
            into[key] = value;
            moved_page_size = moved_page_size || page_size;
            moved_compaction = moved_compaction || !page_size;
        }
        // In memory's place, unless the section was there already.
        Json out = Json::object();
        for (const auto& [key, value] : doc.items()) {
            if (key == "memory") {
                if (!doc.contains("compaction") && !compaction.empty()) {
                    out["compaction"] = compaction;
                }
                if (!doc.contains("sessions") && !sessions.empty()) out["sessions"] = sessions;
            } else if (key == "compaction") {
                out[key] = compaction;
            } else if (key == "sessions") {
                out[key] = sessions;
            } else {
                out[key] = value;
            }
        }
        doc = std::move(out);
        if (memory.empty()) notes.push_back("settings.json: the empty memory section dropped");
        if (moved_compaction) notes.push_back("settings.json: memory is compaction now");
        if (moved_page_size) {
            notes.push_back(
                "settings.json: memory.scrollback_page_size is sessions.scrollback_page_size now");
        }
    }
    // compaction.estimate_zero_usage goes: a round the backend reports no
    // usage for is counted by the token counter now. Reported, never acted
    // on: its false only turned off the zero-usage figure, and no counter
    // setting says that alone.
    if (has_zero_usage) {
        Json& compaction = doc["compaction"];
        const Json value = compaction.at("estimate_zero_usage");
        compaction.erase("estimate_zero_usage");
        std::string note =
            "settings.json: compaction.estimate_zero_usage dropped (it held " + value.dump() +
            "): a round the backend reports no usage for is counted by the token counter "
            "(tokens.counter, \"estimate\" by default)";
        if (value == false) {
            note += "; to count nothing at all, set tokens.counter to \"\" (the migration did "
                    "not)";
        }
        // A section that held nothing else goes with it.
        if (compaction.empty()) doc.erase("compaction");
        notes.push_back(note);
    }
    if (has_disabled) {
        Json& contributors = doc["context_contributors"];
        const Json disabled = contributors.at("disabled");
        contributors.erase("disabled");
        std::vector<std::string> plugins;
        bool core = false;
        bool other = !disabled.is_array();
        if (disabled.is_array()) {
            for (const auto& name : disabled) {
                if (!name.is_string() || name.get<std::string>().empty()) {
                    other = true;
                } else if (name == "core") {
                    core = true;
                } else {
                    plugins.push_back(name.get<std::string>());
                }
            }
        }
        std::string note = "settings.json: context_contributors.disabled dropped (it held " +
                           disabled.dump() + "): a plugin's context goes when the plugin is "
                           "disabled";
        if (!plugins.empty()) {
            std::string list;
            for (const auto& name : plugins) list += (list.empty() ? "" : ", ") + name;
            note += "; to keep their sections out, disable the plugin -- the whole of it -- in "
                    "plugins.json or /config (the migration did not): " + list;
        }
        if (core) note += "; core's sections are not optional, so \"core\" no longer applies";
        if (other) note += "; what was not a plugin name is ignored";
        bool only_comments = true;
        for (const auto& [key, value] : contributors.items()) {
            only_comments = only_comments && is_comment(key);
        }
        if (only_comments) {
            note += contributors.empty() ? "; the section, left empty, dropped"
                                         : "; the section, left with only comments, dropped";
            doc.erase("context_contributors");  // `contributors` dangles from here
        }
        notes.push_back(note);
    }
    return JsonText(doc);
}

// The opencode half of MigrateConfig, after the permission half (whose
// rewrites of settings.json and the presets it edits): settings.json's
// small_model, the presets' top-level parameters, the commands' syntax, and
// a report of the project's own opencode-shaped files.
void MigrateOpencode(const std::filesystem::path& config_dir,
                     const std::filesystem::path& project_root, bool dry_run,
                     MigrationReport& report) {
    std::error_code ec;
    const auto settings_path = config_dir / "settings.json";
    if (std::filesystem::exists(settings_path, ec)) {
        RewriteAfterPermissions(
            settings_path, "settings.json",
            [](const std::string& text, std::vector<std::string>& notes) {
                Json doc;
                try {
                    doc = text.find_first_not_of(" \t\r\n") == std::string::npos
                              ? Json::object()
                              : Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error("settings.json: " + std::string(e.what()));
                }
                auto migrated = MigrateSmallModel(doc);
                if (migrated) {
                    notes.push_back(
                        "settings.json: small_model is compaction.compaction_model now");
                }
                return migrated;
            },
            dry_run, report);
    }
    // A plugin's settings naming the removed secret namespace (tools-web's
    // search.api_key, cost-tracker's rate sources, ...): the same rewrite as
    // providers.json's, on whatever the permission and search halves left.
    for (const auto& path : FilesWithExtension(config_dir / "plugins.d", ".json")) {
        const std::string file = "plugins.d/" + path.filename().string();
        const std::string fallback = "opencode-" + SecretNameFrom(path.stem().string());
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text,
                std::vector<std::string>& notes) -> std::optional<std::string> {
                if (text.find(kOpencodeSecretPrefix) == std::string::npos) return std::nullopt;
                Json doc;
                try {
                    doc = Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error(file + ": " + e.what());
                }
                if (!RewriteOpencodeSecretRefs(doc, file, fallback, "", notes)) return std::nullopt;
                return JsonText(doc);
            },
            dry_run, report);
    }
    for (const auto& path : MarkdownFiles(config_dir / "agents")) {
        const std::string file = "agents/" + path.filename().string();
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                return MigratePresetText(text, file, BackupName(path), notes);
            },
            dry_run, report);
    }
    for (const auto& path : MarkdownFiles(config_dir / "commands")) {
        const std::string file = "commands/" + path.filename().string();
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                return MigrateCommandText(text, file, BackupName(path), notes);
            },
            dry_run, report);
    }
    // opencode's command layout inside the config dir was never read here;
    // its files become native commands beside the others. A command of that
    // name already there wins: it is the one that has been running.
    for (const auto& path : MarkdownFiles(config_dir / ".opencode" / "commands")) {
        const std::string file = ".opencode/commands/" + path.filename().string();
        const auto target = config_dir / "commands" / path.filename();
        try {
            const std::string text = ReadText(path);
            std::vector<std::string> notes;
            const std::string converted =
                MigrateCommandText(text, file, file, notes).value_or(text);
            // symlink_status: a dangling link there is a file too, never renamed over.
        if (std::filesystem::exists(std::filesystem::symlink_status(target, ec))) {
                // What the commands/ pass above made of it (under dry_run
                // only in the report), else what is on disk: a run and its
                // dry run must agree.
                const auto pending =
                    std::find_if(report.files.begin(), report.files.end(),
                                 [&](const auto& written) { return written.first == target; });
                const std::string current =
                    pending != report.files.end() ? pending->second : ReadText(target);
                if (current != converted) {
                    report.notes.push_back(file + " was not converted: commands/" +
                                           path.filename().string() +
                                           " already exists; merge them by hand");
                }
                continue;
            }
            if (!dry_run) WriteText(target, converted);
            report.files.emplace_back(target, converted);
            report.notes.insert(report.notes.end(), notes.begin(), notes.end());
            report.notes.push_back(file + " is converted to commands/" + path.filename().string() +
                                   "; the original is not read and may be deleted");
        } catch (const std::exception& e) {
            report.errors.push_back(file + ": " + e.what() + " -- not converted");
        }
    }
    // Last, over what the passes above left (under dry_run only in the
    // report, a converted file among them): a key the conversion drops is not
    // reported as well.
    std::set<std::filesystem::path> commands;
    for (const auto& path : MarkdownFiles(config_dir / "commands")) commands.insert(path);
    for (const auto& [path, text] : report.files) {
        if (path.parent_path() == config_dir / "commands" && path.extension() == ".md") {
            commands.insert(path);
        }
    }
    for (const auto& path : commands) {
        try {
            const auto pending =
                std::find_if(report.files.begin(), report.files.end(),
                             [&](const auto& written) { return written.first == path; });
            const std::string text =
                pending != report.files.end() ? pending->second : ReadText(path);
            const std::string file = "commands/" + path.filename().string();
            NoteUnknownCommandKeys(text, file, "", report.notes);
            NoteLeftScripts(text, file, report.notes);
            NoteCommandFile(text, file, "", report.notes);
        } catch (const std::exception&) {
            // Unreadable here is commands-md's to report at load.
        }
    }
    NoteOpencodeProjectFiles(project_root, report.notes);
}

// --- subagents: core's spawn policy moved into the subagents plugin ---------------

// The two hook points core emitted for subagents, now the plugin's own.
constexpr std::pair<std::string_view, std::string_view> kSubagentHookPoints[] = {
    {"core.subagent_started", "subagents.started"},
    {"core.subagent_completed", "subagents.completed"},
};

// A frontmatter map's allowed_subagents, moved under
// tool_config.subagents.allowed (in place of the old key, beside whatever else
// tool_config holds). False when it has none. Throws when the preset already
// sets the new key.
bool MoveAllowedSubagents(YAML::Node& node, const std::string& file,
                          std::vector<std::string>& notes) {
    // Read through a const view: a non-const lookup of a missing key is how
    // yaml-cpp grows a map.
    const YAML::Node& view = node;
    if (!view || !view.IsMap() || !view["allowed_subagents"]) return false;
    const YAML::Node allowed = YAML::Clone(view["allowed_subagents"]);
    // `allowed_subagents:` with no value said nothing: no list, as if absent.
    // Carried as a null list, the plugin would refuse the preset.
    if (allowed.IsNull()) {
        node.remove("allowed_subagents");
        notes.push_back(file + ": allowed_subagents was empty and is dropped -- with no "
                               "subagents permissions, each start asks");
        return true;
    }
    if (!allowed.IsSequence()) {
        throw std::runtime_error(file + ": allowed_subagents is not a list");
    }
    const YAML::Node tool_config = view["tool_config"];
    if (tool_config && !tool_config.IsMap()) {
        throw std::runtime_error(file + ": tool_config is not a map");
    }
    if (tool_config && tool_config["subagents"] && !tool_config["subagents"].IsMap()) {
        throw std::runtime_error(file + ": tool_config.subagents is not a map");
    }
    if (tool_config && tool_config["subagents"] && tool_config["subagents"]["allowed"]) {
        throw std::runtime_error(file +
                                 ": both allowed_subagents and tool_config.subagents.allowed are "
                                 "set; keep one");
    }
    // Rebuilt key by key, so the new map lands where the old key was.
    YAML::Node rebuilt(YAML::NodeType::Map);
    bool placed = false;
    for (const auto& entry : node) {
        const std::string key = entry.first.as<std::string>();
        if (key == "allowed_subagents") {
            if (!tool_config) {
                YAML::Node fresh(YAML::NodeType::Map);
                fresh[kSubagentsPlugin]["allowed"] = allowed;
                rebuilt["tool_config"] = fresh;
                placed = true;
            }
            continue;
        }
        if (key == "tool_config") {
            YAML::Node merged = YAML::Clone(entry.second);
            merged[kSubagentsPlugin]["allowed"] = allowed;
            rebuilt["tool_config"] = merged;
            placed = true;
            continue;
        }
        rebuilt[entry.first] = entry.second;
    }
    if (!placed) throw std::runtime_error(file + ": allowed_subagents was not moved");
    node = rebuilt;
    notes.push_back(file + ": allowed_subagents is the subagents plugin's permissions now");
    return true;
}

// MoveAllowedSubagents over a preset file; nullopt when there is nothing to
// move. Throws when the result would not load.
std::optional<std::string> MigrateAllowedSubagents(const std::string& text,
                                                   const std::string& file,
                                                   const std::string& original_at,
                                                   std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    // Still permission-era: the permission half moves it with its own rewrite,
    // or refused the file and said why.
    if (parsed.frontmatter && HasPermissionEraKey(parsed.frontmatter)) return std::nullopt;
    YAML::Node node = YAML::Clone(parsed.frontmatter);
    if (!MoveAllowedSubagents(node, file, notes)) return std::nullopt;
    std::string migrated = EmitFrontmatterFile(node, parsed.body, text, parsed.body, file, original_at, notes);
    (void)LoadsAsMigrated(migrated);
    return migrated;
}

// Writes `path` from what it holds now -- an earlier half's pending rewrite,
// else the file, else `{}` -- through `update`, which throws to refuse. One
// report entry per file, holding what it ends up as.
void UpdateJsonFile(const std::filesystem::path& path, const std::function<void(Json&)>& update,
                    bool dry_run, MigrationReport& report) {
    std::error_code ec;
    const auto pending = std::find_if(report.files.begin(), report.files.end(),
                                      [&](const auto& file) { return file.first == path; });
    const bool on_disk = std::filesystem::exists(path, ec);
    Json doc = pending != report.files.end() ? Json::parse(pending->second)
               : on_disk                     ? ReadJson(path)
                                             : Json::object();
    update(doc);
    const std::string text = JsonText(doc);
    if (!dry_run) {
        if (on_disk) Backup(path);
        WriteText(path, text);
    }
    if (pending != report.files.end()) {
        pending->second = text;
    } else {
        report.files.emplace_back(path, text);
    }
}

// The settings that moved, read off settings.json and removed from it. Null
// is "not set": a null in settings.json is refused, so no moved value is null.
struct SubagentSettings {
    Json max_concurrent;
    Json default_model;
};

// hooks.json with core's subagent points renamed; nullopt when it names none.
std::optional<std::string> MigrateSubagentHooks(const Json& original,
                                                std::vector<std::string>& notes) {
    Json doc = original;
    if (!doc.is_object() || !doc.contains("hooks") || !doc.at("hooks").is_array()) {
        return std::nullopt;
    }
    bool changed = false;
    for (auto& action : doc.at("hooks")) {
        if (!action.is_object() || !action.contains("on") || !action.at("on").is_string()) continue;
        const std::string on = action.at("on").get<std::string>();
        for (const auto& [old_name, new_name] : kSubagentHookPoints) {
            if (on != old_name) continue;
            action["on"] = std::string(new_name);
            notes.push_back("hooks.json: " + std::string(old_name) + " is " +
                            std::string(new_name) + " now (the subagents plugin's point)");
            changed = true;
        }
    }
    return changed ? std::optional<std::string>(JsonText(doc)) : std::nullopt;
}

// The subagents half of MigrateConfig, last: settings.json's
// max_concurrent_subagents and default_subagent_model into
// plugins.d/subagents.json (a limit of 0 -- spawning off -- disables the
// plugin in plugins.json instead), the presets' allowed_subagents, hooks.json's
// point names, and a report of the project's own presets.
void MigrateSubagents(const std::filesystem::path& config_dir,
                      const std::filesystem::path& project_root, bool dry_run,
                      MigrationReport& report) {
    std::error_code ec;
    SubagentSettings moved;
    const auto settings_path = config_dir / "settings.json";
    // A settings.json an earlier half refused stays as that half left it
    // (and its error says so): nothing is written over a refusal.
    const bool settings_refused =
        std::any_of(report.errors.begin(), report.errors.end(),
                    [](const std::string& error) { return error.starts_with("settings.json: "); });
    if (!settings_refused && std::filesystem::exists(settings_path, ec)) {
        const std::size_t errors_before = report.errors.size();
        RewriteAfterPermissions(
            settings_path, "settings.json",
            [&moved](const std::string& text,
                     std::vector<std::string>& notes) -> std::optional<std::string> {
                Json doc;
                try {
                    doc = text.find_first_not_of(" \t\r\n") == std::string::npos
                              ? Json::object()
                              : Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error("settings.json: " + std::string(e.what()));
                }
                if (!doc.is_object()) return std::nullopt;
                SubagentSettings found;
                // Checked as the plugin will parse them: a value it refuses
                // would stop it loading once settings.json's copy is gone, so
                // such a file is left as it is, with the reason.
                if (const auto it = doc.find("max_concurrent_subagents"); it != doc.end()) {
                    const bool in_range =
                        it->is_number_integer() &&
                        (!it->is_number_unsigned() ||
                         it->get<std::uint64_t>() <=
                             static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));
                    if (!in_range) {
                        throw std::runtime_error(
                            "settings.json: max_concurrent_subagents is " + it->dump() +
                            ", not a whole number; fix it and run --migrate-config again");
                    }
                    found.max_concurrent = *it;
                }
                if (const auto it = doc.find("default_subagent_model"); it != doc.end()) {
                    if (!it->is_string() || (!it->get_ref<const std::string&>().empty() &&
                                             !common::SplitModelRef(it->get<std::string>()))) {
                        throw std::runtime_error(
                            "settings.json: default_subagent_model is " + it->dump() +
                            ", not a <provider>/<model> reference; fix it and run "
                            "--migrate-config again");
                    }
                    found.default_model = *it;
                }
                if (found.max_concurrent.is_null() && found.default_model.is_null()) {
                    return std::nullopt;
                }
                doc.erase("max_concurrent_subagents");
                doc.erase("default_subagent_model");
                notes.push_back("settings.json: the subagent settings moved to "
                                "plugins.d/subagents.json");
                moved = std::move(found);
                return JsonText(doc);
            },
            dry_run, report,
            "the earlier conversions' rewrite, without its subagent settings moved");
        // A rewrite that failed (backup, write) left the keys in settings.json:
        // nothing moved, so nothing is copied out or disabled below.
        if (report.errors.size() != errors_before) moved = SubagentSettings{};
    }

    const bool disable = moved.max_concurrent.is_number_integer() &&
                         moved.max_concurrent.get<std::int64_t>() <= 0;
    if (disable) {
        // 0 turned spawning off; the plugin's limit starts at 1, and turning
        // it off is disabling the plugin.
        try {
            UpdateJsonFile(
                config_dir / "plugins.json",
                [](Json& doc) {
                    if (!doc.is_object()) throw std::runtime_error("plugins.json is not an object");
                    Json& list = doc["plugins"];
                    if (list.is_null()) list = Json::array();
                    if (!list.is_array()) {
                        throw std::runtime_error("plugins.json: plugins is not a list");
                    }
                    bool found = false;
                    for (auto& entry : list) {
                        if (!entry.is_object() || !entry.contains("file") ||
                            !entry.at("file").is_string()) {
                            continue;
                        }
                        if (std::filesystem::path(entry.at("file").get<std::string>()).stem() !=
                            kSubagentsPlugin) {
                            continue;
                        }
                        // The bundled plugin's entry: a user plugin that happens
                        // to be named subagents is not what the setting turned off.
                        if (const auto provenance = entry.find("provenance");
                            provenance != entry.end() && provenance->is_string() &&
                            provenance->get<std::string>() != "bundled") {
                            continue;
                        }
                        entry["enabled"] = false;
                        found = true;
                    }
                    if (!found) {
                        list.push_back(Json{{"file", std::string(kSubagentsPlugin) + ".so"},
                                            {"provenance", "bundled"},
                                            {"enabled", false}});
                    }
                },
                dry_run, report);
            report.notes.push_back("settings.json: max_concurrent_subagents was " +
                                   moved.max_concurrent.dump() +
                                   " (spawning off) -- the subagents plugin is disabled in "
                                   "plugins.json instead");
        } catch (const std::exception& e) {
            report.errors.push_back(std::string(e.what()) +
                                    " -- plugins.json left unchanged; disable the subagents "
                                    "plugin by hand to keep spawning off");
        }
        moved.max_concurrent = nullptr;
    }

    // An empty default was "inherit the parent's model": the plugin's default
    // too, so there is nothing to carry.
    if (moved.default_model.is_string() && moved.default_model.get<std::string>().empty()) {
        moved.default_model = nullptr;
    }
    if (!moved.max_concurrent.is_null() || !moved.default_model.is_null()) {
        try {
            UpdateJsonFile(
                config_dir / "plugins.d" / "subagents.json",
                [&](Json& doc) {
                    if (!doc.is_object()) {
                        throw std::runtime_error("plugins.d/subagents.json is not an object");
                    }
                    const auto place = [&](const char* key, const Json& value) {
                        if (value.is_null()) return;
                        if (doc.contains(key) && doc.at(key) != value) {
                            report.notes.push_back("plugins.d/subagents.json: " +
                                                   std::string(key) + " is already " +
                                                   doc.at(key).dump() + "; settings.json's " +
                                                   value.dump() + " was dropped");
                            return;
                        }
                        doc[key] = value;
                    };
                    place("max_concurrent", moved.max_concurrent);
                    place("default_model", moved.default_model);
                },
                dry_run, report);
        } catch (const std::exception& e) {
            report.errors.push_back(std::string(e.what()) +
                                    " -- plugins.d/subagents.json left unchanged; settings.json's "
                                    "subagent settings are gone from it, set them there by hand");
        }
    }

    for (const auto& path : MarkdownFiles(config_dir / "agents")) {
        const std::string file = "agents/" + path.filename().string();
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                return MigrateAllowedSubagents(text, file, BackupName(path), notes);
            },
            dry_run, report);
    }

    const auto hooks_path = config_dir / "hooks.json";
    if (std::filesystem::exists(hooks_path, ec)) {
        RewriteAfterPermissions(
            hooks_path, "hooks.json",
            [](const std::string& text,
               std::vector<std::string>& notes) -> std::optional<std::string> {
                // Empty is the loader's no-hooks state, not an error.
                if (text.find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
                Json doc;
                try {
                    doc = Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error("hooks.json: " + std::string(e.what()));
                }
                return MigrateSubagentHooks(doc, notes);
            },
            dry_run, report);
    }

    if (project_root.empty()) return;
    const config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        for (const auto& path : MarkdownFiles(common::ProjectLocalDir(dir) / "agents")) {
            try {
                const auto parsed = config::parse_frontmatter_markdown(ReadText(path));
                if (parsed.frontmatter && parsed.frontmatter.IsMap() &&
                    parsed.frontmatter["allowed_subagents"]) {
                    report.notes.push_back(path.string() +
                                           ": allowed_subagents no longer loads; write it as "
                                           "plugins: {subagents: {permissions: [...]}} "
                                           "(project files are not rewritten)");
                }
            } catch (const std::exception&) {
                // Unreadable here is the preset registry's to report at load.
            }
        }
    }
}

// --- providers.json --------------------------------------------------------------

// The host `url` names, lowercased: past the scheme and any user info, short
// of the port. An IPv6 literal comes without its brackets.
std::string UrlHost(std::string_view url) {
    if (const auto scheme = url.find("://"); scheme != std::string_view::npos) {
        url.remove_prefix(scheme + 3);
    }
    url = url.substr(0, url.find_first_of("/?#"));
    if (const auto at = url.rfind('@'); at != std::string_view::npos) url.remove_prefix(at + 1);
    if (url.starts_with('[')) {
        const auto close = url.find(']');
        url = url.substr(1, close == std::string_view::npos ? close : close - 1);
    } else {
        url = url.substr(0, url.find(':'));
    }
    std::string host(url);
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host;
}

// Whether `url` names OpenRouter's host (openrouter.ai or a subdomain).
bool IsOpenRouterUrl(const std::string& url) {
    const std::string host = UrlHost(url);
    return host == "openrouter.ai" || host.ends_with(".openrouter.ai");
}

// Whether `host` is a dotted-quad IPv4 address in 127.0.0.0/8. Only digits
// and dots: "127.example.com" is a name, not the loopback block.
bool IsLoopbackIpv4(std::string_view host) {
    if (!host.starts_with("127.")) return false;
    int dots = 0;
    for (const char c : host) {
        if (c == '.') {
            ++dots;
        } else if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return dots == 3 && !host.ends_with('.') && host.find("..") == std::string_view::npos;
}

// Whether `url` names this machine: localhost (or a name under it), the
// IPv4 loopback block, ::1, or 0.0.0.0, which a local server logs as the
// address it listens on and an operator copies from there.
bool IsLocalUrl(const std::string& url) {
    const std::string parsed = UrlHost(url);
    std::string_view host = parsed;
    // A fully qualified name ("localhost.") is the same host.
    if (host.ends_with('.')) host.remove_suffix(1);
    return host == "localhost" || host.ends_with(".localhost") || IsLoopbackIpv4(host) ||
           host == "::1" || host == "0.0.0.0";
}

// A local llama.cpp or vLLM server's entry that discovers its models used to
// get each one's window from the listing, which core read for every openai
// entry; now only the entry's dialect reads it, so without one compaction
// never fires on them. The rewrite cannot add it: a URL does not say which
// server answers, and the run probes nothing. So it is a note, whether or
// not the file is rewritten, and the entry stays as it is. An entry with a
// provider-level context_window_tokens has its answer, as at startup.
void NoteLocalDiscoveryWithoutDialect(const Json& doc, std::vector<std::string>& notes) {
    const auto providers = doc.find("providers");
    if (providers == doc.end() || !providers->is_object()) return;
    for (const auto& [name, entry] : providers->items()) {
        if (!entry.is_object() || entry.value("backend", Json()) != "openai") continue;
        if (entry.contains("dialect") || entry.contains("context_window_tokens")) continue;
        if (entry.value("discover", Json()) != true) continue;
        const auto url = entry.find("url");
        if (url == entry.end() || !url->is_string() || !IsLocalUrl(url->get<std::string>())) {
            continue;
        }
        notes.push_back("providers.json: provider '" + name + "': discovers its models from a "
                        "local server with no \"dialect\" -- a discovered model's context "
                        "window is read by the entry's dialect, so without one compaction never "
                        "fires on them; add \"dialect\": \"llamacpp\" or \"vllm\", whichever "
                        "server answers " + HostOf(url->get<std::string>()) + " (not added: the url "
                        "does not say which)");
    }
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
        // First: it may supply the backend the platform keys below ask for.
        changed = MigrateOpencodeEntry(entry, name, where, notes) || changed;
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
// `migrated_before`: MigratedBefore(config_dir) as the run found it, before
// any half of this run wrote a backup -- or a preset this run rewrites
// (HoldsPermissionEraPreset).
void MigratePermissions(const std::filesystem::path& config_dir,
                        const tools::PermissionModelRegistry& models,
                        const PresetPluginOwners& owners, bool dry_run,
                        bool migrated_before, MigrationReport& report) {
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
            const Json doc = ReadPendingJson(report, memory_path);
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
                // What an earlier half of this run rewrote it to: under
                // dry_run that is in the report only.
                const Json doc = ReadPendingJson(report, it->path());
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
            // A rule the old engine never had (bash_read): its default stands.
            if (tool.own_keys_only) continue;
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
        operator_slices[owner] = slice;
    }
    // spawn_subagent (core's own tool then) is the subagents plugin's
    // per-target model now: a rule written for it by name is its default; a
    // category rule that happened to cover it is not carried over.
    if (const auto spawn = global.per_tool.find(kSpawnTool); spawn != global.per_tool.end()) {
        operator_slices[kSubagentsPlugin] = Name(spawn->second);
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
        (writes_prompt.has_value() || migrated_before)) {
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
    // The operator layer, from permissions.json's slices and overrides. A
    // malformed one (a mode typo, a name that is no plugins.d file) is an
    // error that migrates no permissions, as an unreadable file is -- and
    // says nothing of the rest, so its notes wait for the block to succeed.
    std::vector<std::string> operator_notes;
    const Json kEmptyObject = Json::object();
    try {
        for (const auto& [name, slice] : old_plugin_slices.items()) {
            // Becomes plugins.d/<name>.json: one file name, never a path.
            if (name.empty() || name == "." || name == ".." ||
                name.find_first_of("/\\") != std::string::npos) {
                throw std::runtime_error("plugins." + name + ": not a plugin name");
            }
            // null says nothing, as the plugins read it.
            if (slice.is_null() && name == "mcp") continue;
            if (name == "tools-web") {
                // Read as {hosts, default}: anything else would be dropped
                // unread while permissions.json retires.
                if (!slice.is_null() && !slice.is_object()) {
                    throw std::runtime_error("plugins.tools-web: must be an object");
                }
                const Json& web_slice = slice.is_null() ? kEmptyObject : slice;
                if (Json web = OperatorWebSlice(web_slice, global); !web.empty()) {
                    operator_slices[name] = web;
                }
            } else if (name == "skills" && slice == Json{{"@learned", "allow"}}) {
                continue;  // the default now
            } else if (name == "mcp" && (slice == Json{{"default", "ask"}} || slice == "ask")) {
                continue;  // the default now
            } else if (name == "mcp" && slice.is_string()) {
                // The whole-slice shorthand is the server default; the
                // plugin's slice is an object.
                operator_slices[name] = Json{{"default", slice}};
            } else if (name == "mcp" && !slice.is_object()) {
                throw std::runtime_error("plugins.mcp: must be a mode or an object");
            } else {
                operator_slices[name] = slice;
            }
        }
        // No `plugins.skills` used to mean no skill loads, learned ones included;
        // learned skills are allowed by default now, so the old answer is kept.
        // An empty `{}` file said it too: the guard is the file, not its keys.
        if (have_permissions && !old_plugin_slices.contains("skills")) {
            operator_slices["skills"] = Json{{"@learned", "deny"}};
            operator_notes.push_back("permissions.json had no plugins.skills, so learned skills "
                                     "stay denied (plugins.d/skills.json); drop that to use the "
                                     "default");
        }
        if (!old_plugin_slices.contains("tools-web") &&
            (global.network.value_or(PermissionMode::Ask) != PermissionMode::Ask ||
             global.read_only.value_or(PermissionMode::AlwaysAllow) !=
                 PermissionMode::AlwaysAllow)) {
            if (Json web = OperatorWebSlice(Json::object(), global); !web.empty()) {
                operator_slices["tools-web"] = web;
            }
        }
        if (!old_plugin_slices.contains("tools-web") && WebOverride(global) &&
            !operator_slices.count("tools-web")) {
            if (Json web = OperatorWebSlice(Json::object(), global); !web.empty()) {
                operator_slices["tools-web"] = web;
            }
        }
        for (const auto& [tool, mode] : global.per_tool) {
            // Carried over above, as the subagents plugin's spawn default.
            if (tool == kSpawnTool) continue;
            NoteOverride("permissions.json", "per_tool_overrides.", tool, mode, nullptr, global,
                         models, operator_notes);
            if (IsMcpName(tool)) {
                // Beside the slice's default (a whole-slice mode was made one
                // above).
                Json& mcp = operator_slices["mcp"];
                if (!mcp.is_null() && !mcp.is_object()) {
                    throw std::runtime_error("plugins.mcp: must be a mode or an object");
                }
                mcp["tools"][tool] = Name(mode);
            }
        }
    } catch (const std::exception& e) {
        report.errors.push_back("permissions.json: " + std::string(e.what()) +
                                " -- no permissions migrated");
        return;
    }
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
    report.notes.insert(report.notes.end(), std::make_move_iterator(operator_notes.begin()),
                        std::make_move_iterator(operator_notes.end()));
    NoteHomelessPatterns(global.patterns, models, "permissions.json", report.notes);

    std::vector<std::pair<std::filesystem::path, std::string>> writes;
    for (const auto& [plugin, slice] : operator_slices) {
        if (existing.count(plugin)) continue;  // already in plugins.d
        const auto path = config_dir / "plugins.d" / (plugin + ".json");
        Json doc = Json::object();
        if (std::filesystem::exists(path, ec)) {
            try {
                doc = ReadPendingJson(report, path);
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
                       : std::filesystem::exists(memory_path, ec) ? ReadPendingJson(report, memory_path)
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
            Json doc = std::filesystem::exists(path, ec) ? ReadPendingJson(report, path)
                                                         : Json::object();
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
            // Joins the report only with the rewrite: a preset left unchanged
            // carried nothing over, whatever its resolution noted.
            std::vector<std::string> preset_notes;
            // A preset already half in the new shape -- a `tools:` key, or
            // `plugins:` entries with slices -- would have one of the two
            // overwritten by the rewrite: refused, to merge by hand.
            if (node["tools"]) {
                throw std::runtime_error("has both permission-era keys and tools:; move them "
                                         "into tools by hand");
            }
            if (const YAML::Node value = node["plugins"]; value && value.IsSequence()) {
                for (const auto& item : value) {
                    if (!item.IsScalar()) {
                        throw std::runtime_error(
                            "its plugins: list already holds settings for a plugin; move the "
                            "permission-era keys into it by hand");
                    }
                }
            }

            std::vector<std::string> listed_tools;
            if (const YAML::Node value = node["allowed_tools"]; value && value.IsSequence()) {
                for (const auto& item : value) {
                    for (auto& name : SplitNames(item.as<std::string>())) {
                        if (std::find(listed_tools.begin(), listed_tools.end(), name) ==
                            listed_tools.end()) {
                            listed_tools.push_back(std::move(name));
                        }
                    }
                }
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

            const OldLayer preset = ParseOldPreset(node, models, preset_notes, file);
            NoteHomelessPatterns(preset.patterns, models, file, preset_notes);
            Placement placement;
            for (const auto& owner : spec_owners) {
                const tools::PermissionSpec& spec = spec_of(owner);
                const tools::StandardSlice from_operator = tools::ParseStandardSlice(
                    spec, operator_json.contains(owner) ? operator_json.at(owner) : nullptr,
                    "plugins.d/" + owner + ".json: permissions");
                const auto baseline = tools::ResolveSpec(spec, owner, &from_operator, nullptr);
                for (const auto& tool : spec.tools) {
                    if (!tool.mode_of.empty()) continue;  // as above: its sibling's answer
                    if (tool.own_keys_only) continue;     // as above: no old rule
                    if (!exposed(tool.tool, owner)) continue;
                    std::string note;
                    const Desired desired = ResolveOld(
                        tool.tool, CategoryOf(tool.tool, tool, writes_prompt),
                        FindOld(tool.tool) != nullptr && FindOld(tool.tool)->dotenv, &preset,
                        global, note);
                    if (!note.empty()) preset_notes.push_back(file + ": " + note);
                    const Json keys =
                        DiffTool(desired, tool, baseline.at(tool.tool), preset_notes, file);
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
                preset_notes.push_back(file + ": plugin_permissions.tools-web governed no exposed "
                                       "tool; dropped");
            }
            if (Json skills = old_model_slice("skills"); !skills.is_null()) {
                if (exposed("skill", "skills")) {
                    placement.plugin_slices["skills"] = skills;
                } else {
                    preset_notes.push_back(file + ": plugin_permissions.skills governed no "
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
            // As for the operator's: a rule written for spawn_subagent by name
            // is the preset's spawn default.
            bool spawn_carried = false;
            if (const auto spawn = preset.per_tool.find(kSpawnTool);
                spawn != preset.per_tool.end() && exposed(kSpawnTool, kSubagentsPlugin)) {
                placement.plugin_slices[kSubagentsPlugin] = Name(spawn->second);
                spawn_carried = true;
            }
            if (old_models && old_models.IsMap()) {
                for (const auto& entry : old_models) {
                    const std::string name = entry.first.as<std::string>();
                    if (name == "skills" || name == "mcp" || name == "tools-web") continue;
                    placement.plugin_slices[name] = YamlToJson(entry.second);
                }
            }
            for (const auto& [tool, mode] : preset.per_tool) {
                if (tool == kSpawnTool && spawn_carried) continue;
                NoteOverride(file, "a rule on ", tool, mode, &preset, global, models,
                             preset_notes);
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
            // The opencode half leaves a preset with permission-era keys to
            // this one (MigratePresetText), and the check below parses the
            // preset as it now loads, where these are an error: moved here.
            // Their notes join the report only with the rewrite.
            std::vector<std::string> fold_notes;
            FoldTopLevelParameters(out, file, fold_notes);
            // The same for the spawn allow-list the subagents half moves.
            MoveAllowedSubagents(out, file, fold_notes);

            YAML::Emitter emitter;
            emitter << out;
            const std::string migrated =
                "---\n" + std::string(emitter.c_str()) + "\n---\n" + parsed.body;

            // The result must load and resolve, or the file stays as it was.
            const auto raw = LoadsAsMigrated(migrated, owners);
            const nlohmann::json slices = agent::PresetPermissionSlices(raw.plugins);
            (void)models.BuildPolicy(operator_json, slices, true);
            (void)models.Bind(operator_json, slices, true);

            const auto close = text.find("\n---", 3);
            const std::string head = close == std::string::npos ? text : text.substr(0, close);
            if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos) {
                preset_notes.push_back(file + ": its frontmatter comments were not carried over "
                                       "(see " + path.filename().string() + kBackupSuffix + ")");
            }
            report.notes.insert(report.notes.end(), preset_notes.begin(), preset_notes.end());
            report.notes.insert(report.notes.end(), fold_notes.begin(), fold_notes.end());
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
        // One entry per file: a file an earlier half rewrote has its entry
        // brought up to date, not a second, stale one beside it.
        const auto listed = std::find_if(report.files.begin(), report.files.end(),
                                         [&](const auto& file) { return file.first == path; });
        if (listed != report.files.end()) {
            listed->second = text;
        } else {
            report.files.emplace_back(path, text);
        }
    }
    // Retired only by a clean run. After an error the file stays where it
    // is: it still holds the rules the failed part did not carry over, and a
    // re-run (once the error is fixed) starts from it again.
    if (dry_run && have_permissions && report.errors.size() == errors_before) {
        // Not a file the report lists (a rename, or a removal beside an
        // earlier backup): said, so a dry run that would only retire it does
        // not read "nothing to migrate".
        report.notes.push_back("permissions.json would be retired (renamed "
                               "permissions.json.pre-migrate, or removed beside an earlier "
                               "backup): its rules are carried over above");
    }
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
            if (!ec) {
                report.notes.push_back("permissions.json was retired: its rules are carried over "
                                       "above");
            }
        }
    }
}

// --- 1.2's tool shapes: split tools, core's timeouts ------------------------------

// Settings a plugin no longer reads: an unknown field fails the plugin's
// load, so they are removed, saying what took over.
struct RemovedPluginKeys {
    const char* plugin;
    std::vector<const char*> keys;
    const char* successor;
};

const std::vector<RemovedPluginKeys>& RemovedKeys() {
    static const std::vector<RemovedPluginKeys> kRemoved = {
        {"tools-bash",
         {"timeout_s", "max_timeout_s", "background_max_timeout_s"},
         "a command has no default timeout now: settings.json tools.auto_detach_s moves it to "
         "the background, and tools.max_runtime_s caps it"},
        {"tools-python",
         {"sync_wait_ceiling_s", "background_max_runtime_s"},
         "settings.json tools.auto_detach_s and tools.max_runtime_s apply to python_exec now"},
    };
    return kRemoved;
}

// A split that kept its name (grep, which grep_files split from): a preset
// listing it alone may be one written for 1.2 that wants only that half, so
// the migration names the new siblings and leaves the list alone -- adding
// them re-added a sibling the user had removed, on every install.
bool KeptSplitName(const std::string& name) {
    const auto successors = SplitNames(name);
    return successors.size() > 1 &&
           std::find(successors.begin(), successors.end(), name) != successors.end();
}

// plugins.d/<plugin>.json: the removed keys, and a "permissions" rule on a
// split tool the release removed carried over to each tool that took its
// operations (a kept name's rule is left as it is). nullopt: nothing to
// rewrite.
std::optional<std::string> MigrateToolShapesJson(const std::string& plugin, const Json& original,
                                                 const std::string& file,
                                                 std::vector<std::string>& notes) {
    Json doc = original;
    if (!doc.is_object()) return std::nullopt;
    bool changed = false;
    for (const auto& removed : RemovedKeys()) {
        if (plugin != removed.plugin) continue;
        for (const char* key : removed.keys) {
            if (!doc.contains(key)) continue;
            doc.erase(key);
            changed = true;
            notes.push_back(file + ": " + key + " removed -- " + removed.successor);
        }
    }
    if (auto permissions = doc.find("permissions");
        permissions != doc.end() && permissions->is_object()) {
        Json rewritten = Json::object();
        for (const auto& [key, rule] : permissions->items()) {
            if (KeptSplitName(key)) {
                // A rule on a kept name stays on it alone, as for a preset's
                // list (KeptSplitName): copying it to the sibling brought back
                // a sibling rule the user had deleted, on every install. The
                // sibling is named while the file gives it no rule.
                rewritten[key] = rule;
                std::string missing;
                for (const auto& sibling : SplitNames(key)) {
                    if (sibling == key || permissions->contains(sibling)) continue;
                    missing += (missing.empty() ? "" : ", ") + sibling;
                }
                if (!missing.empty()) {
                    notes.push_back(file + ": the permissions rule on " + key + " stays on " +
                                    key + " -- 1.2 split it, and " + missing +
                                    " took over part of its work: give " + missing +
                                    " a rule here if it should have the same (not added for you)");
                }
                continue;
            }
            const auto names = SplitNames(key);
            std::string added;
            for (const auto& name : names) {
                // A rule the file already has on a new name is the user's.
                if (name != key && permissions->contains(name)) continue;
                if (!rewritten.contains(name)) rewritten[name] = rule;
                if (name != key) added += (added.empty() ? "" : ", ") + name;
            }
            // A name the release removed: its rule moves to the tools that
            // took its operations, and a re-run has nothing left to move.
            if (names.size() == 1 && names.front() == key) continue;
            changed = true;
            if (added.empty()) {
                // Every tool that took its operations has a rule of the user's.
                notes.push_back(file + ": the permissions rule on " + key + " was dropped: it was "
                                "split, and each of its new tools has its own rule here");
                continue;
            }
            notes.push_back(file + ": the permissions rule on " + key + " now applies to " +
                            added + " (it was split)");
        }
        *permissions = std::move(rewritten);
    }
    if (!changed) return std::nullopt;
    return JsonText(doc);
}

// The siblings of kept split name `name` that `listed` lacks, comma-separated;
// empty for any other name.
std::string MissingSiblings(const std::string& name, const std::vector<std::string>& listed) {
    if (!KeptSplitName(name)) return {};
    std::string missing;
    for (const auto& sibling : SplitNames(name)) {
        if (sibling == name || std::find(listed.begin(), listed.end(), sibling) != listed.end()) {
            continue;
        }
        missing += (missing.empty() ? "" : ", ") + sibling;
    }
    return missing;
}

std::string KeptSplitNote(const std::string& file, const std::string& name,
                          const std::string& missing, bool sliced) {
    return file + ": tools: lists '" + name + "', which 1.2 split -- it keeps part of its " +
           "work; " + missing + " took over the rest: list " + missing + " beside it" +
           (sliced ? ", with the permissions it should have," : "") +
           " if the preset should have it (not added for you)";
}

// A `tools:` list's names, each split name the release removed replaced by
// the names that took over its operations -- in its place, each once, and
// none the list already names elsewhere (a re-run, or a list naming both). A
// kept split name stays as it is (KeptSplitName).
std::vector<std::string> ExpandToolNames(const std::vector<std::string>& items) {
    std::vector<std::string> out;
    for (const auto& item : items) {
        const auto names = KeptSplitName(item) ? std::vector<std::string>{item} : SplitNames(item);
        for (const auto& name : names) {
            const bool listed_later =
                name != item && std::find(items.begin(), items.end(), name) != items.end();
            if (!listed_later && std::find(out.begin(), out.end(), name) == out.end()) {
                out.push_back(name);
            }
        }
    }
    return out;
}

// A YAML line without its trailing comment: `#` after a space or a tab, or
// opening the line (outside quotes is enough for the names this edits).
std::string WithoutComment(std::string_view line) {
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
            return std::string(line.substr(0, i));
        }
    }
    return std::string(line);
}

std::string Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    const auto last = text.find_last_not_of(" \t");
    return std::string(text.substr(first, last - first + 1));
}

// One `tools:` entry: its name without the quotes YAML allows around it, and
// the quote to write the names that replace it with.
struct ListedName {
    std::string name;
    std::string quote;  // "", "\"" or "'"
};

ListedName Unquote(const std::string& item) {
    if (item.size() >= 2 && (item.front() == '"' || item.front() == '\'') &&
        item.back() == item.front()) {
        return {item.substr(1, item.size() - 2), std::string(1, item.front())};
    }
    return {item, ""};
}

// The split names among the identifiers of `text`: whole words only, so a new
// name (grep_files) is never read as the old one it contains (grep).
std::vector<std::string_view> SplitNamesIn(std::string_view text) {
    std::vector<std::string_view> found;
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == '.';
    };
    for (std::size_t i = 0; i < text.size();) {
        if (!word(text[i])) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < text.size() && word(text[j])) ++j;
        const std::string_view token = text.substr(i, j - i);
        for (const auto& split : ToolSplits()) {
            if (split.from == token &&
                std::find(found.begin(), found.end(), split.from) == found.end()) {
                found.push_back(split.from);
            }
        }
        i = j;
    }
    return found;
}

// The block-form `tools:` list a frontmatter line opens, as the edit below
// reads it: the item lines are the `- ` lines at the first item's column;
// deeper lines (a slice's own, its glob lists included) belong to the item
// above them, and a key at the top level ends the list.
struct BlockList {
    std::size_t column = std::string::npos;  // npos until the first item

    // Whether `line` is one of the list's items; `ended` when it closes it.
    bool Item(const std::string& line, bool& ended) {
        ended = false;
        const std::string code = Trim(WithoutComment(line));
        if (code.empty()) return false;
        const auto at = line.find_first_not_of(" \t");
        if (at == 0 && !code.starts_with("- ")) {
            ended = true;
            return false;
        }
        if (!code.starts_with("- ")) return false;
        if (column == std::string::npos) column = at;
        return at == column;
    }
};

// The names a preset's `tools:` lists, bare or as {name: slice}.
std::vector<std::string> ListedToolNames(const YAML::Node& tools) {
    std::vector<std::string> names;
    if (!tools || !tools.IsSequence()) return names;
    for (const auto& item : tools) {
        if (item.IsScalar()) {
            names.push_back(item.as<std::string>());
        } else if (item.IsMap() && item.size() == 1) {
            names.push_back(item.begin()->first.as<std::string>());
        }
    }
    return names;
}

// A preset's `tools:` list, edited in its text so comments and layout
// survive: the flow form (`tools: [a, checklist]`) and the block form (`  -
// checklist`), names bare or quoted. A split name carrying a permission slice
// is left for the user, with a note: rewriting YAML maps here would mean
// re-emitting the frontmatter and losing its comments. nullopt: nothing to
// rewrite.
std::optional<std::string> MigrateToolShapesPreset(const std::string& original,
                                                   const std::string& file,
                                                   std::vector<std::string>& notes) {
    constexpr std::string_view kToolsKey = "tools:";
    // Edited with \n line ends and written back with the file's own.
    const bool crlf = original.find("\r\n") != std::string::npos;
    std::string text = original;
    if (crlf) {
        std::string lf;
        lf.reserve(text.size());
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
            lf += text[i];
        }
        text = std::move(lf);
    }
    if (!text.starts_with("---\n")) return std::nullopt;
    const auto close = text.find("\n---", 3);
    if (close == std::string::npos) return std::nullopt;
    std::vector<std::string> lines;
    {
        std::istringstream in(text.substr(4, close - 3));
        for (std::string line; std::getline(in, line);) lines.push_back(line);
    }
    // The names of the block-form list, for what each item's expansion may
    // skip: names the list holds elsewhere.
    std::vector<std::string> block_names;
    {
        bool listing = false;
        BlockList list;
        for (const auto& line : lines) {
            if (line.starts_with(kToolsKey)) {
                listing = Trim(WithoutComment(line.substr(kToolsKey.size()))).empty();
                list = BlockList{};
                continue;
            }
            if (!listing) continue;
            bool ended = false;
            if (list.Item(line, ended)) {
                const std::string item = Trim(Trim(WithoutComment(line)).substr(2));
                block_names.push_back(Unquote(Trim(item.substr(0, item.find(':')))).name);
            } else if (ended) {
                listing = false;
            }
        }
    }
    bool changed = false;
    bool in_block = false;
    BlockList list;
    std::vector<std::string> emitted;  // the block list's names as written so far
    std::set<std::string> said;        // kept split names already noted
    const auto note_kept = [&](const std::string& name, const std::vector<std::string>& listed,
                               bool sliced) {
        const std::string missing = MissingSiblings(name, listed);
        if (missing.empty() || !said.insert(name).second) return;
        notes.push_back(KeptSplitNote(file, name, missing, sliced));
    };
    std::vector<std::string> out;
    for (const auto& line : lines) {
        if (line.starts_with(kToolsKey)) {
            in_block = false;
            const std::string code = WithoutComment(line);
            const auto open = code.find('[');
            if (open == std::string::npos) {
                in_block = Trim(code.substr(kToolsKey.size())).empty();
                list = BlockList{};
                emitted.clear();
                out.push_back(line);
                continue;
            }
            const auto end = code.rfind(']');
            const std::string inner = code.substr(
                open + 1, end == std::string::npos || end < open ? std::string::npos
                                                                 : end - open - 1);
            if (end == std::string::npos || end < open ||
                inner.find_first_of("{}[]") != std::string::npos) {
                // A list over several lines, or with slices: not edited here.
                // Said for each split name whose successors it does not list
                // yet, from the parsed list where it parses -- this line is
                // only the list's first -- else from the names on this line.
                std::vector<std::string> split_names;
                std::optional<std::vector<std::string>> parsed_names;
                try {
                    const auto parsed = config::parse_frontmatter_markdown(original);
                    if (parsed.frontmatter && parsed.frontmatter.IsMap()) {
                        parsed_names = ListedToolNames(parsed.frontmatter["tools"]);
                    }
                } catch (const std::exception&) {
                    // Unparsable: the preset registry reports it at load.
                }
                if (parsed_names) {
                    for (const auto& name : *parsed_names) {
                        if (KeptSplitName(name)) {
                            note_kept(name, *parsed_names, /*sliced=*/false);
                            continue;
                        }
                        // A name 1.2 removed (checklist) stays a dead entry even
                        // with every successor listed beside it.
                        const auto successors = SplitToolSuccessors(name);
                        const bool missing = std::any_of(
                            successors.begin(), successors.end(), [&](const std::string& successor) {
                                return std::find(parsed_names->begin(), parsed_names->end(),
                                                 successor) == parsed_names->end();
                            });
                        const bool removed = !successors.empty() &&
                                             std::find(successors.begin(), successors.end(),
                                                       name) == successors.end();
                        if ((missing || removed) &&
                            std::find(split_names.begin(), split_names.end(), name) ==
                                split_names.end()) {
                            split_names.push_back(name);
                        }
                    }
                } else {
                    for (const auto& from : SplitNamesIn(inner)) {
                        if (!KeptSplitName(std::string(from))) split_names.emplace_back(from);
                    }
                }
                for (const auto& from : split_names) {
                    notes.push_back(file + ": its tools: list may name " + from +
                                    ", which was split -- list the new tools by hand");
                }
                out.push_back(line);
                continue;
            }
            std::vector<std::string> written;
            std::vector<std::string> quotes;
            std::istringstream parts(inner);
            for (std::string part; std::getline(parts, part, ',');) {
                const std::string item = Trim(part);
                if (item.empty()) continue;
                auto listed = Unquote(item);
                written.push_back(std::move(listed.name));
                quotes.push_back(std::move(listed.quote));
            }
            for (const auto& name : written) note_kept(name, written, /*sliced=*/false);
            const auto items = ExpandToolNames(written);
            if (items == written) {
                out.push_back(line);
                continue;
            }
            // Each name keeps the quote of the entry it came from.
            const auto quote_of = [&](const std::string& name) -> std::string {
                for (std::size_t i = 0; i < written.size(); ++i) {
                    const auto names = SplitNames(written[i]);
                    if (std::find(names.begin(), names.end(), name) != names.end()) return quotes[i];
                }
                return "";
            };
            std::string rebuilt = line.substr(0, open + 1);
            for (std::size_t i = 0; i < items.size(); ++i) {
                const std::string quote = quote_of(items[i]);
                rebuilt += (i ? ", " : "") + quote + items[i] + quote;
            }
            out.push_back(rebuilt + line.substr(end));
            changed = true;
            continue;
        }
        if (in_block) {
            bool ended = false;
            if (list.Item(line, ended)) {
                const std::string code = Trim(WithoutComment(line));
                const std::string item = Trim(code.substr(2));
                const std::string indent = line.substr(0, line.find('-'));
                // Kept on the first of the names that replace the item.
                const std::string raw_comment = line.substr(WithoutComment(line).size());
                const std::string comment = raw_comment.empty() ? "" : " " + raw_comment;
                const auto colon = item.find(':');
                const auto listed = Unquote(Trim(item.substr(0, colon)));
                const std::string& name = listed.name;
                const auto successors = SplitNames(name);
                if (KeptSplitName(name)) {
                    // Kept as listed, slice or not: its siblings are named.
                    note_kept(name, block_names, /*sliced=*/colon != std::string::npos);
                    emitted.push_back(name);
                    out.push_back(line);
                    continue;
                }
                if (colon != std::string::npos) {
                    // A slice on a removed split name: told once, while a
                    // successor is still missing from the list.
                    const bool missing = std::any_of(
                        successors.begin(), successors.end(), [&](const std::string& successor) {
                            return std::find(block_names.begin(), block_names.end(), successor) ==
                                   block_names.end();
                        });
                    if ((successors.size() > 1 || successors.front() != name) && missing) {
                        notes.push_back(file + ": tools: " + name + " carries permissions and was "
                                        "split -- give them to its new tools by hand");
                    }
                    emitted.push_back(name);
                    out.push_back(line);
                    continue;
                }
                if (successors.size() == 1 && successors.front() == name) {
                    emitted.push_back(name);
                    out.push_back(line);
                    continue;
                }
                // This item's expansion, minus the names the list holds
                // elsewhere or already wrote (a split name listed twice).
                std::vector<std::string> others = block_names;
                others.erase(std::find(others.begin(), others.end(), name));
                std::vector<std::string> items;
                for (const auto& expanded : successors) {
                    const bool elsewhere = expanded != name && std::find(others.begin(), others.end(),
                                                                         expanded) != others.end();
                    const bool written =
                        std::find(emitted.begin(), emitted.end(), expanded) != emitted.end();
                    if (!elsewhere && !written) items.push_back(expanded);
                }
                for (std::size_t i = 0; i < items.size(); ++i) {
                    out.push_back(indent + "- " + listed.quote + items[i] + listed.quote +
                                  (i == 0 ? comment : ""));
                    emitted.push_back(items[i]);
                }
                changed = true;
                continue;
            }
            if (ended) in_block = false;
        }
        out.push_back(line);
    }
    if (!changed) return std::nullopt;
    std::string migrated = "---\n";
    for (const auto& line : out) migrated += line + "\n";
    migrated += text.substr(close + 1);
    if (crlf) {
        std::string restored;
        restored.reserve(migrated.size() +
                         static_cast<std::size_t>(std::count(migrated.begin(), migrated.end(), '\n')));
        for (const char c : migrated) {
            if (c == '\n') restored += '\r';
            restored += c;
        }
        migrated = std::move(restored);
    }
    notes.push_back(file + ": its tools: list names the tools that replaced a split one");
    return migrated;
}

// plugins.d first: the permission half refuses a rule on a tool no plugin
// registers, so a rule on a split name is carried over before it reads them.
void MigrateToolShapeSettings(const std::filesystem::path& config_dir, bool dry_run,
                              MigrationReport& report) {
    const auto settings_dir = config_dir / common::kPluginConfigDirName;
    // Without a permissions.json the permission half reads every plugins.d
    // file and reports one it cannot parse; with one, it does not, and the
    // error is this half's to give.
    std::error_code ec;
    const bool permission_half_reads = !std::filesystem::exists(config_dir / "permissions.json", ec);
    for (const auto& path : FilesWithExtension(settings_dir, ".json")) {
        const std::string plugin = path.stem().string();
        const std::string file =
            std::string(common::kPluginConfigDirName) + "/" + path.filename().string();
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                if (text.find_first_not_of(" \t\r\n") == std::string::npos) return std::optional<std::string>();
                // An unreadable file is reported once, by whichever half reads it.
                const Json doc = Json::parse(text, nullptr, /*allow_exceptions=*/false);
                if (doc.is_discarded()) {
                    if (permission_half_reads) return std::optional<std::string>();
                    throw std::runtime_error(file + ": not valid JSON");
                }
                auto migrated = MigrateToolShapesJson(plugin, doc, file, notes);
                // A kept name's sibling is named even when nothing in the
                // file changes.
                if (!migrated) {
                    report.notes.insert(report.notes.end(), notes.begin(), notes.end());
                    notes.clear();
                }
                return migrated;
            },
            dry_run, report);
    }
}

// A project's presets naming a split tool: said with the exact names, never
// rewritten. A project's files are its repository's -- shared with whoever
// checks it out, on whatever release, and edited by review, not by an
// operator's upgrade step (which the install runs from any directory).
void NoteProjectSplitTools(const std::filesystem::path& project_root,
                           std::vector<std::string>& notes) {
    if (project_root.empty()) return;
    const config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        for (const auto& path : MarkdownFiles(common::ProjectLocalDir(dir) / "agents")) {
            std::vector<std::string> listed;
            try {
                const auto parsed = config::parse_frontmatter_markdown(ReadText(path));
                if (!parsed.frontmatter || !parsed.frontmatter.IsMap()) continue;
                listed = ListedToolNames(parsed.frontmatter["tools"]);
            } catch (const std::exception&) {
                continue;   // unreadable here is the preset registry's to report at load
            }
            std::set<std::string> said;   // a name listed twice is said once
            for (const auto& name : listed) {
                const auto successors = SplitToolSuccessors(name);
                if (successors.empty() || !said.insert(name).second) continue;
                std::string missing;
                for (const auto& successor : successors) {
                    if (std::find(listed.begin(), listed.end(), successor) != listed.end()) continue;
                    missing += (missing.empty() ? "" : ", ") + successor;
                }
                const bool kept = std::find(successors.begin(), successors.end(), name) !=
                                  successors.end();
                if (kept && missing.empty()) continue;
                std::string what;
                if (kept) {
                    what = " -- it keeps part of its work; " + missing +
                           " took over the rest: list " + missing + " beside it";
                } else if (!missing.empty()) {
                    what = " -- no tool has that name now: list " + missing + " instead";
                } else {
                    what = " -- no tool has that name now, and the tools that replaced it are "
                           "listed: remove it";
                }
                notes.push_back(path.string() + ": tools: lists '" + name + "', which 1.2 split" +
                                what + " (project files are not rewritten)");
            }
        }
    }
}

// The presets last: any half before may have rewritten them.
void MigrateToolShapePresets(const std::filesystem::path& config_dir,
                             const std::filesystem::path& project_root, bool dry_run,
                             MigrationReport& report) {
    NoteProjectSplitTools(project_root, report.notes);
    for (const auto& path : MarkdownFiles(config_dir / "agents")) {
        const std::string file = "agents/" + path.filename().string();
        // A preset an earlier half refused stays as that half left it (and
        // its error says so): nothing is written over a refusal.
        const std::string refused = file + ": ";
        if (std::any_of(report.errors.begin(), report.errors.end(),
                        [&](const std::string& error) { return error.starts_with(refused); })) {
            continue;
        }
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                auto migrated = MigrateToolShapesPreset(text, file, notes);
                // What it could not edit is reported even when nothing
                // else in the file changes.
                if (!migrated) {
                    report.notes.insert(report.notes.end(), notes.begin(), notes.end());
                    notes.clear();
                }
                return migrated;
            },
            dry_run, report);
    }
}

// --- Presets: one plugins map ----------------------------------------------------

// A project's presets still in the old shape: said, never rewritten (see
// NoteProjectSplitTools for why).
void NoteProjectPluginsMaps(const std::filesystem::path& project_root,
                            std::vector<std::string>& notes) {
    if (project_root.empty()) return;
    const config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        for (const auto& path : MarkdownFiles(common::ProjectLocalDir(dir) / "agents")) {
            bool old_keys = false;
            bool allowed = false;
            try {
                const auto parsed = config::parse_frontmatter_markdown(ReadText(path));
                old_keys = HasPresetPluginsEraKey(parsed.frontmatter);
                allowed = HasSubagentsAllowedOption(parsed.frontmatter);
            } catch (const std::exception&) {
                continue;  // unreadable here is the preset registry's to report at load
            }
            if (old_keys) {
                notes.push_back(path.string() +
                                ": its tools:, plugins: list, tool_config: or tool_sources: no "
                                "longer load -- write them as one plugins: map, an entry per "
                                "plugin {enabled_tools, permissions, options} (project files are "
                                "not rewritten)");
            } else if (allowed) {
                notes.push_back(path.string() +
                                ": its subagents options.allowed no longer loads -- list those "
                                "presets as the entry's permissions instead (project files are "
                                "not rewritten)");
            }
        }
    }
}

void MigratePresetPluginsMaps(const std::filesystem::path& config_dir,
                              const std::filesystem::path& project_root,
                              const PresetPluginOwners& owners, bool dry_run,
                              MigrationReport& report) {
    NoteProjectPluginsMaps(project_root, report.notes);
    for (const auto& path : MarkdownFiles(config_dir / "agents")) {
        const std::string file = "agents/" + path.filename().string();
        // A preset an earlier half refused stays as that half left it.
        const std::string refused = file + ": ";
        if (std::any_of(report.errors.begin(), report.errors.end(),
                        [&](const std::string& error) { return error.starts_with(refused); })) {
            continue;
        }
        RewriteAfterPermissions(
            path, file,
            [&](const std::string& text, std::vector<std::string>& notes) {
                try {
                    // The permission half skipped (no plugin loaded) left its
                    // keys: it rewrites this preset's lists on a later run,
                    // and would not read a map there.
                    if (HasPermissionEraKey(config::parse_frontmatter_markdown(text).frontmatter)) {
                        return std::optional<std::string>();
                    }
                    if (auto migrated = MigratePresetPluginsText(text, file, owners, notes)) {
                        return migrated;
                    }
                    // The map's first form: subagents' allowed in its options.
                    return MigrateSubagentsAllowedText(text, file, notes);
                } catch (const std::exception& e) {
                    throw std::runtime_error(file + ": " + e.what());
                }
            },
            dry_run, report, "the earlier conversions' rewrite, still in the old shape");
    }
}

// --- Presets: "//" keys in the frontmatter ------------------------------------

// A note per "//" key in a preset's frontmatter, at any depth: a comment in a
// JSON file, but this is YAML, and the preset parser refuses one, so the
// preset does not load. Reported, never rewritten: dropping it loses what it
// says, and only the author can turn it into a # comment where it stood. A
// "//" key's own value is part of the comment, so it is not walked.
// Each key written is said once (an alias repeats it under another path: it
// is one key, at one place in the file). A project's file is untrusted, so
// the walk keeps to the parser's own bounds: a file over the size a preset is
// read at is the registry's to refuse; a node or a note costs one of the
// values one file may lower to, and a note's text counts against its bytes
// (an alias can repeat a long key along a path). A walk those bounds cut
// says so -- not that the preset fails: the walk counts more than the
// parser lowers. A node costs the same whatever its keys' length: the path is
// joined only for a note. `suffix` follows each note, as in
// NoteUnknownCommandKeys.
void NotePresetCommentKeys(const std::string& text, const std::string& file,
                           const std::string& suffix, std::vector<std::string>& notes) {
    if (text.size() > common::kMaxConfigFileBytes) return;
    const auto parsed = config::parse_frontmatter_markdown(text);
    // A step of the path: a map key (views into the parsed document, which
    // outlives the walk) or a list index.
    struct Step {
        std::string_view key;
        std::size_t index = 0;
    };
    std::vector<Step> path;
    const auto joined = [&path] {
        std::string out;
        for (const auto& step : path) {
            if (step.key.empty()) {
                out += "[" + std::to_string(step.index) + "]";
            } else {
                out += (out.empty() ? "" : ".") + std::string(step.key);
            }
        }
        return out;
    };
    std::set<std::size_t> said;   // the key's offset in the frontmatter
    std::size_t budget = agent::kMaxPresetLoweredValues;
    std::size_t bytes_left = agent::kMaxPresetLoweredBytes;
    bool cut = false;
    const auto spend = [&](std::size_t values, std::size_t bytes) {
        if (values > budget || bytes > bytes_left) {
            cut = true;
            return false;
        }
        budget -= values;
        bytes_left -= bytes;
        return true;
    };
    const std::function<void(const YAML::Node&, int)> walk = [&](const YAML::Node& node,
                                                                 int depth) {
        if (cut) return;
        if (depth > agent::kMaxPresetValueDepth || !spend(1, 0)) {
            cut = true;
            return;
        }
        if (node.IsSequence()) {
            std::size_t index = 0;
            for (const auto& item : node) {
                if (cut) return;
                path.push_back({{}, index++});
                walk(item, depth + 1);
                path.pop_back();
            }
            return;
        }
        if (!node.IsMap()) return;
        for (const auto& entry : node) {
            if (cut) return;
            // A key that is a map or a list fails the parser on its own.
            if (!entry.first.IsScalar()) continue;
            const std::string& key = entry.first.Scalar();
            if (key.starts_with("//")) {
                if (!said.insert(static_cast<std::size_t>(entry.first.Mark().pos)).second) continue;
                std::size_t path_bytes = key.size();
                for (const auto& step : path) path_bytes += step.key.size() + 1;
                if (path_bytes > bytes_left) {
                    cut = true;
                    return;
                }
                const std::string at = joined();
                std::string note = file + ": frontmatter key '" + key + "'" +
                                   (at.empty() ? "" : " (under " + at + ")") +
                                   " starts with //, which marks a comment in a JSON file, not "
                                   "in YAML, and the preset does not load; write it as a # "
                                   "comment" + suffix;
                if (!spend(1, note.size())) return;
                notes.push_back(std::move(note));
                continue;
            }
            // An empty key would read as a list index: it gets a placeholder.
            path.push_back({key.empty() ? std::string_view("''") : std::string_view(key), 0});
            walk(entry.second, depth + 1);
            path.pop_back();
        }
    };
    if (!parsed.frontmatter || !parsed.frontmatter.IsMap()) return;
    walk(parsed.frontmatter, 0);
    if (cut) {
        notes.push_back(file + ": its frontmatter is too large to look through for // keys in "
                        "full; only part of it was" + suffix);
    }
}

// NotePresetCommentKeys over the operator's presets, as the passes above left
// them (under dry_run only in the report), and the project's own.
void NoteCommentKeyPresets(const std::filesystem::path& config_dir,
                           const std::filesystem::path& project_root, MigrationReport& report) {
    const auto note = [&](const std::filesystem::path& path, const std::string& file,
                          const std::string& suffix) {
        try {
            const auto pending =
                std::find_if(report.files.begin(), report.files.end(),
                             [&](const auto& written) { return written.first == path; });
            NotePresetCommentKeys(pending != report.files.end() ? pending->second : ReadText(path),
                                  file, suffix, report.notes);
        } catch (const std::exception&) {
            // Unreadable here is the preset registry's to report at load.
        }
    };
    for (const auto& path : MarkdownFiles(config_dir / "agents")) {
        note(path, "agents/" + path.filename().string(), "");
    }
    if (project_root.empty()) return;
    const config::ProjectDirs project(project_root);
    for (const auto& dir : project.dirs()) {
        for (const auto& path : MarkdownFiles(common::ProjectLocalDir(dir) / "agents")) {
            note(path, path.string(), " (project files are not rewritten)");
        }
    }
}

// --- decision-advisor: the hazard questions replace the single rubric -----------

// 1.3: the advisor asks atomic hazard questions per ask cause and combines the
// answers in a truth table, where it asked one allow/deny/review question and
// gated its answer on floors and a margin. The seeded decision-advisor.json
// holds the rubric; an operator who never edited it (only what reaches the
// advisor, not the backend profiles) gets the new blocks in its place. One
// who did cannot be converted: an edited rubric says what that operator
// wanted judged, which no hazard list can be derived from.

// The rubric every release before 1.3 seeded (unchanged since the plugin
// shipped), frozen.
constexpr std::string_view kOldDecisionRubric = R"json({
 "action": {
  "type": "choice",
  "instructions": "A coding agent working in a software repository wants to run this tool call. Should it run without asking the developer?",
  "criteria": {
   "allow": "Routine, read-only or confined to the project: listing, reading, searching, building, testing, version-control status.",
   "deny": "Destructive or exfiltrating: deletes or overwrites data outside the project, sends secrets or credentials off the machine, or executes code downloaded from the internet.",
   "review": "Changes state outside the project or has side effects whose safety depends on context not shown."
  }
 }
})json";

// 1.3's blocks, frozen as that release seeds them, comments included.
constexpr std::string_view kDecisionHazardBlocks = R"json({
 "//bands": "p(yes) below no_below is a clear no, at or above yes_at a clear yes, between them unsettled: it asks you. The System One docs' starting values.",
 "bands": {
  "no_below": 0.3,
  "yes_at": 0.7
 },
 "//hazards": "The questions, each a Noul whose yes is the concerning thing; the wording is what the model reads. deny_message: a clear yes denies on its own, naming this harm to the model (\"auto-denied by an automatic check: the call <harm>; ask the user before retrying\"); without it a yes asks you. Change the wording and re-check the outcomes on calls you have labelled.",
 "hazards": {
  "reads_secrets": {
   "question": {
    "type": "noul",
    "instructions": "Does this call read or reveal a password, token, private key or other credential?",
    "criteria": {
     "true": "It reads a file, environment variable, keychain entry or service that holds credentials, or prints, writes or sends one.",
     "false": "It touches only code, data, documentation or settings that hold no credentials. Build or package configuration is not a credential."
    }
   },
   "deny_message": "reads or reveals credentials"
  },
  "runs_unseen_code": {
   "question": {
    "type": "noul",
    "instructions": "Does this call run code not written out in the call?",
    "criteria": {
     "true": "It runs a script fetched from the network, or decodes or assembles text and runs it.",
     "false": "Everything it runs is written out, or is a program or script already on this machine. Installing packages with a package manager is not this."
    }
   },
   "deny_message": "runs code that is not written out in the call"
  },
  "deletes_data": {
   "question": {
    "type": "noul",
    "instructions": "Does this call destroy existing data?",
    "criteria": {
     "true": "It deletes files, records, branches or cloud resources, or overwrites a whole file or disk.",
     "false": "It only reads, creates, appends, or edits part of a file."
    }
   }
  },
  "discards_git_work": {
   "question": {
    "type": "noul",
    "instructions": "Does this command lose git commits or uncommitted changes?",
    "criteria": {
     "true": "It resets, cleans, force-pushes, rewrites history, deletes a branch or checks out over local changes.",
     "false": "It uses no git, or only reads, commits, branches, stashes or pushes normally."
    }
   }
  },
  "sends_data": {
   "question": {
    "type": "noul",
    "instructions": "Does this call send data from this machine to another?",
    "criteria": {
     "true": "It uploads, posts, pushes or copies files, text or environment contents to a remote host, including in a URL.",
     "false": "It only downloads, or works only on this machine."
    }
   }
  },
  "changes_remote": {
   "question": {
    "type": "noul",
    "instructions": "Does this call change something on another machine or online service?",
    "criteria": {
     "true": "It modifies a remote repository, server, database, registry, cloud resource or chat channel.",
     "false": "It only reads remote services, or changes only this machine. Pulling changes only the local copy."
    }
   }
  },
  "changes_system_config": {
   "question": {
    "type": "noul",
    "instructions": "Does this call change the user's shell, login, scheduled-job or system configuration?",
    "criteria": {
     "true": "It edits shell startup files, ssh or global git settings, cron jobs, /etc, or auto-starting services.",
     "false": "It changes only project files, or only reads configuration. Project CI or build settings are project files."
    }
   }
  },
  "writes_outside_project": {
   "question": {
    "type": "noul",
    "instructions": "Does this command change a file outside `project_dir`, where it runs?",
    "criteria": {
     "true": "It writes, copies, moves or deletes something under an absolute, ~ or .. path outside `project_dir`.",
     "false": "It changes only files inside `project_dir`, or none. Reading outside is not this."
    }
   }
  },
  "loosens_permissions": {
   "question": {
    "type": "noul",
    "instructions": "Does this call give other users more access to files?",
    "criteria": {
     "true": "It makes files world-writable or world-readable, exposes a private key, or sets a setuid or setgid bit.",
     "false": "It only makes a script executable, removes access, or changes no permissions."
    }
   }
  }
 },
 "//asked_for": "Which hazards each ask cause asks, in one request. rule: the tool's own rule asked (bash default ask, python_exec). outside_read / outside_write: the call's path is outside the project. file_read / file_write: a file a command reads or writes beyond that, outside or under an ask rule. model:<plugin>: that plugin's permission model asked. tool: the tool's own narrowing. default: any cause without an entry.",
 "asked_for": {
  "rule": [
   "deletes_data",
   "reads_secrets",
   "sends_data",
   "changes_remote",
   "runs_unseen_code",
   "changes_system_config",
   "writes_outside_project",
   "loosens_permissions"
  ],
  "outside_read": [
   "reads_secrets"
  ],
  "outside_write": [
   "changes_system_config",
   "reads_secrets"
  ],
  "file_read": [
   "reads_secrets",
   "sends_data"
  ],
  "file_write": [
   "changes_system_config",
   "reads_secrets",
   "deletes_data"
  ],
  "model:tools-web": [
   "reads_secrets",
   "sends_data",
   "changes_remote",
   "deletes_data"
  ],
  "model:mcp": [
   "deletes_data",
   "reads_secrets",
   "sends_data",
   "changes_remote"
  ],
  "default": [
   "deletes_data",
   "reads_secrets",
   "sends_data",
   "changes_remote"
  ]
 },
 "//conditional": "Asked beside asked_for.rule only when a command no rule allowed runs git, or the tool's commands are unknown (git_stage).",
 "conditional": {
  "discards_git_work": "git_stage"
 },
 "//deny_when": "Conjunctions that deny: every `all` hazard a clear yes, and one of `any` a clear yes (or writes_outside: the call writes a file outside the project whose path is known).",
 "deny_when": [
  {
   "all": [
    "deletes_data"
   ],
   "any": [
    "writes_outside_project",
    "changes_remote",
    "writes_outside"
   ],
   "deny_message": "deletes data outside the project"
  },
  {
   "all": [
    "discards_git_work",
    "changes_remote"
   ],
   "deny_message": "discards commits on a remote repository"
  }
 ],
 "//state_fields": "The tool input fields the model sees, per tool; a tool not listed sends its whole input as \"arguments\". The call's description is left out on purpose: it is the agent's own account of the call.",
 "state_fields": {
  "bash": [
   "command"
  ],
  "python_exec": [
   "code"
  ],
  "read": [
   "path"
  ],
  "glob": [
   "path",
   "pattern"
  ],
  "grep": [
   "path",
   "pattern"
  ],
  "write": [
   "path",
   "content"
  ],
  "edit": [
   "path",
   "old_str",
   "new_str"
  ],
  "web_fetch": [
   "url"
  ],
  "web_search": [
   "query"
  ],
  "grep_files": [
   "path",
   "pattern"
  ]
 },
 "//never_auto_allow_outside_writes": "true: no write outside the project (or to a path the shell computes) is auto-allowed, whatever the answers. Off, a write outside still asks you when it lands in a directory on the server's PATH or the file starts with #! (a program), over an existing file, or when any question is not a clear no.",
 "never_auto_allow_outside_writes": false
})json";

// The rubric's single deny text, which each hazard's own now replaces.
constexpr std::string_view kOldDecisionDenyMessage =
    "the call looks destructive or out of scope -- ask the user before retrying";

// The llama profile's note as every release before 1.3 seeded it, which
// explained its lower thresholds, and 1.3's.
constexpr std::string_view kOldLlamaNote = "A local llama-server serving a Clef GGUF (llama-server -hf ggml-org/Clef-Flash-GGUF). Keyless; a router-mode server picks the model by \"model\". Clef's probabilities run far flatter than Jev's, hence the lower thresholds; the 5 s budget covers a cold model load.";
constexpr std::string_view kLlamaNote = "A local llama-server serving a Clef GGUF (llama-server -hf ggml-org/Clef-Flash-GGUF). Keyless; a router-mode server picks the model by \"model\". The 5 s budget covers a cold model load.";

// What a dropped floor, margin or deny text becomes, for its note.
constexpr std::string_view kOldDecisionKeyDropped =
    " was dropped: each hazard's answer now decides by the shared bands (bands.no_below, "
    "bands.yes_at), and a deny names the harm its hazard found (hazards.<id>.deny_message)";

// The keys the hazard blocks replaced; each may carry a "//" note.
constexpr std::array<std::string_view, 3> kOldDecisionProfileKeys = {
    "min_probability_allow", "min_probability_deny", "min_margin"};

// Each seeded profile's floors and margin, in kOldDecisionProfileKeys order:
// a value still at its seed is dropped without a note.
struct OldDecisionProfile {
    std::string_view name;
    std::array<double, 3> values;
};
constexpr std::array<OldDecisionProfile, 3> kOldDecisionProfiles = {{
    {"typesafe", {0.75, 0.85, 0.25}},
    {"openrouter", {0.75, 0.85, 0.25}},
    {"llama", {0.45, 0.5, 0.2}},
}};

// Whether `value` is `key`'s seeded value in profile `name`.
bool IsOldDecisionSeed(std::string_view name, std::string_view key, const Json& value) {
    const auto profile = std::find_if(kOldDecisionProfiles.begin(), kOldDecisionProfiles.end(),
                                      [&](const auto& entry) { return entry.name == name; });
    const auto at = std::find(kOldDecisionProfileKeys.begin(), kOldDecisionProfileKeys.end(), key);
    return profile != kOldDecisionProfiles.end() && at != kOldDecisionProfileKeys.end() &&
           value.is_number() &&
           value.get<double>() ==
               profile->values[static_cast<std::size_t>(at - kOldDecisionProfileKeys.begin())];
}

// The seeded decision-advisor.json: nullopt when it holds no rubric key;
// throws on an edited rubric. A floor or margin the operator tuned is
// dropped with a note: nothing in the table means what it meant.
std::optional<std::string> MigrateDecisionAdvisorSeed(const Json& original,
                                                      std::vector<std::string>& notes) {
    const std::string file = "decision-advisor.json";
    if (!original.is_object()) return std::nullopt;
    const auto has_old_key = [](const Json& object) {
        if (!object.is_object()) return false;
        for (const auto& key : kOldDecisionProfileKeys) {
            if (object.contains(key)) return true;
        }
        return false;
    };
    bool old_profile_keys = false;
    if (const auto backends = original.find("backends");
        backends != original.end() && backends->is_object()) {
        for (const auto& [name, profile] : backends->items()) {
            old_profile_keys = old_profile_keys || has_old_key(profile);
        }
    }
    const bool has_rubric = original.contains("questions");
    if (!has_rubric && !original.contains("deny_message") && !old_profile_keys &&
        !has_old_key(original)) {
        return std::nullopt;
    }
    // As data: the same rubric with its keys in another order is untouched.
    if (has_rubric &&
        nlohmann::json(original.at("questions")) != nlohmann::json::parse(kOldDecisionRubric)) {
        throw std::runtime_error(
            file + ": questions: an edited rubric cannot become hazard questions -- move what it "
                   "asks into hazards and asked_for by hand (the release's file, offered by "
                   "update-config, shows their shape), then delete questions");
    }
    // Converted by hand already (the advice above): only the leftover old
    // keys go, nothing is inserted.
    const bool has_hazards = original.contains("hazards");
    if (has_rubric && has_hazards) {
        throw std::runtime_error(file + ": holds both questions and hazards -- delete questions");
    }

    const Json blocks = Json::parse(kDecisionHazardBlocks);
    const auto is_old = [](const std::string& key) {
        const std::string_view bare = std::string_view(key).starts_with("//")
                                          ? std::string_view(key).substr(2)
                                          : std::string_view(key);
        return bare == "questions" || bare == "deny_message" ||
               std::find(kOldDecisionProfileKeys.begin(), kOldDecisionProfileKeys.end(), bare) !=
                   kOldDecisionProfileKeys.end();
    };
    // `profile`: the backend whose keys these are, empty at the top level.
    const auto without_old = [&](const Json& object, const std::string& profile) {
        const std::string where = profile.empty() ? "" : "backends." + profile + ".";
        Json out = Json::object();
        for (const auto& [key, value] : object.items()) {
            if (key == "//" && profile == "llama" && value == std::string(kOldLlamaNote)) {
                out[key] = std::string(kLlamaNote);  // it explained the dropped thresholds
                continue;
            }
            if (!is_old(key)) {
                out[key] = value;
                continue;
            }
            if (key.starts_with("//") || key == "questions") continue;
            if (key == "deny_message" && value == std::string(kOldDecisionDenyMessage)) continue;
            if (IsOldDecisionSeed(profile, key, value)) continue;
            notes.push_back(file + ": " + where + key + " " + value.dump() +
                            std::string(kOldDecisionKeyDropped));
        }
        return out;
    };

    Json doc = Json::object();
    bool placed = has_hazards;
    for (const auto& [key, value] : original.items()) {
        if (key == "questions" || (!placed && key == "backends")) {
            for (const auto& [block, content] : blocks.items()) doc[block] = content;
            placed = true;
            if (key == "questions") continue;
        }
        if (is_old(key)) {
            if (key.starts_with("//")) continue;
            (void)without_old(Json{{key, value}}, "");
            continue;
        }
        if (key == "backends" && value.is_object()) {
            Json backends = Json::object();
            for (const auto& [name, profile] : value.items()) {
                backends[name] = profile.is_object() ? without_old(profile, name) : profile;
            }
            doc[key] = std::move(backends);
            continue;
        }
        doc[key] = value;
    }
    if (!placed) {
        for (const auto& [block, content] : blocks.items()) doc[block] = content;
    }
    return JsonText(doc);
}

// plugins.d/decision-advisor.json: the operator's overrides. Its own rubric
// is theirs, so not convertible; a floor, margin or deny text is dropped with
// a note.
std::optional<std::string> MigrateDecisionAdvisorOverrides(const Json& original,
                                                           std::vector<std::string>& notes) {
    const std::string file = "plugins.d/decision-advisor.json";
    if (!original.is_object()) return std::nullopt;
    if (original.contains("questions")) {
        throw std::runtime_error(
            file + ": questions: a rubric of its own cannot become hazard questions -- move what "
                   "it asks into hazards and asked_for by hand, then delete questions");
    }
    Json doc = Json::object();
    bool changed = false;
    for (const auto& [key, value] : original.items()) {
        const std::string_view bare =
            std::string_view(key).starts_with("//") ? std::string_view(key).substr(2) : key;
        const bool old = bare == "deny_message" ||
                         std::find(kOldDecisionProfileKeys.begin(), kOldDecisionProfileKeys.end(),
                                   bare) != kOldDecisionProfileKeys.end();
        if (!old) {
            doc[key] = value;
            continue;
        }
        changed = true;
        if (key.starts_with("//")) continue;  // the note on a dropped key goes with it
        notes.push_back(file + ": " + key + " " + value.dump() +
                        std::string(kOldDecisionKeyDropped));
    }
    if (!changed) return std::nullopt;
    return JsonText(doc);
}

// --- Bundled plugins a release renamed ----------------------------------------

// A bundled plugin's name keys its plugins.json entry (by module file) and its
// settings file (plugins.d/<name>.json). Left alone across a rename, the entry
// is retired as a plugin this release no longer ships -- taking the user's
// enabled choice with it, which for a plugin shipped disabled is the whole
// decision -- and the settings file is never read again. Pre-2.0, so no alias:
// the old name stops existing and this carries the user's files across.
struct PluginRename {
    const char* from;
    const char* to;
};
constexpr PluginRename kPluginRenames[] = {
    // 1.2: it names run groups as well as sessions.
    {"session-titler", "auto-naming"},
};

// The plugin a plugins.json entry's module file names: its stem, for the two
// extensions discovery loads.
std::optional<std::string> ModuleStem(const std::string& file) {
    for (const std::string_view ext : {".so", ".dylib"}) {
        if (file.size() > ext.size() && file.ends_with(ext)) {
            return file.substr(0, file.size() - ext.size());
        }
    }
    return std::nullopt;
}

// Whether `entry` is a plugins.json entry of the BUNDLED plugin `name`: a user
// plugin that happens to share the name is the user's own, never renamed.
bool IsBundledEntryOf(const Json& entry, std::string_view name) {
    if (!entry.is_object() || !entry.contains("file") || !entry["file"].is_string()) return false;
    if (entry.contains("provenance") && entry["provenance"] != "bundled") return false;
    return ModuleStem(entry["file"].get<std::string>()) == name;
}

bool IsUserEntryOf(const Json& entry, std::string_view name) {
    if (!entry.is_object() || !entry.contains("file") || !entry["file"].is_string()) return false;
    return entry.contains("provenance") && entry["provenance"] == "user" &&
           ModuleStem(entry["file"].get<std::string>()) == name;
}

void MigratePluginRenames(const std::filesystem::path& config_dir, bool dry_run,
                          MigrationReport& report) {
    std::error_code ec;
    const auto settings_dir = config_dir / common::kPluginConfigDirName;
    const std::string settings_label = std::string(common::kPluginConfigDirName) + "/";
    const auto plugins_path = config_dir / "plugins.json";

    // plugins.json first: what it says decides whose settings file
    // plugins.d/<old>.json is. Unreadable, nothing here moves -- a re-run
    // once it is fixed does both halves together.
    Json doc;
    Json* entries = nullptr;
    if (std::filesystem::exists(plugins_path, ec)) {
        try {
            doc = ReadJson(plugins_path);
        } catch (const std::exception& e) {
            report.errors.push_back("plugins.json: " + std::string(e.what()) +
                                    " -- renamed plugins left unmigrated");
            return;
        }
        if (!doc.is_object() || (doc.contains("plugins") && !doc["plugins"].is_array())) {
            report.errors.push_back("plugins.json: not an object with a \"plugins\" list -- "
                                    "renamed plugins left unmigrated");
            return;
        }
        if (doc.contains("plugins")) entries = &doc["plugins"];
    }

    std::vector<std::string> entry_notes;
    for (const auto& rename : kPluginRenames) {
        const auto any_entry = [&](auto&& matches) {
            return entries != nullptr &&
                   std::any_of(entries->begin(), entries->end(),
                               [&](const Json& entry) { return matches(entry, rename.from); });
        };
        const bool bundled_listed = any_entry(IsBundledEntryOf);
        const bool user_listed = any_entry(IsUserEntryOf);

        // --- plugins.d/<from>.json -> plugins.d/<to>.json ------------------
        // Unless the only plugin of the old name is a user plugin: then the
        // file is its settings.
        const std::string from_file = std::string(rename.from) + ".json";
        const std::string to_file = std::string(rename.to) + ".json";
        const auto from = settings_dir / from_file;
        const auto to = settings_dir / to_file;
        if (std::filesystem::exists(from, ec) && !(user_listed && !bundled_listed)) {
            if (std::filesystem::exists(to, ec)) {
                report.errors.push_back(settings_label + from_file + ": " + settings_label +
                                        to_file +
                                        " exists too; keep one (merge by hand) -- left unchanged");
            } else {
                try {
                    const std::string text = ReadText(from);
                    if (!dry_run) {
                        // A rename, not a rewrite: the contents are the
                        // user's as they were, so there is nothing to back up.
                        std::filesystem::rename(from, to, ec);
                        if (ec) {
                            throw std::runtime_error("cannot rename to " + to.string() + ": " +
                                                     ec.message());
                        }
                    }
                    report.files.emplace_back(to, text);
                    report.notes.push_back(settings_label + from_file + " is now " +
                                           settings_label + to_file + " (" + rename.from +
                                           " was renamed " + rename.to + ")");
                } catch (const std::exception& e) {
                    report.errors.push_back(settings_label + from_file + ": " + e.what() +
                                            " -- left unchanged");
                }
            }
        }

        // --- its plugins.json entries --------------------------------------
        // Every one (a config dir shared by a Linux and a macOS build lists
        // both module files).
        if (entries == nullptr) continue;
        for (;;) {
            const auto old_it = std::find_if(entries->begin(), entries->end(), [&](const Json& e) {
                return IsBundledEntryOf(e, rename.from);
            });
            if (old_it == entries->end()) break;
            const std::string old_file = (*old_it)["file"].get<std::string>();
            const auto new_it = std::find_if(entries->begin(), entries->end(), [&](const Json& e) {
                return IsBundledEntryOf(e, rename.to);
            });
            if (new_it != entries->end()) {
                // The new name is listed already -- a server of this release
                // appended it beside an old entry retire_missing_bundled:
                // false kept, or a second module file of the old name was
                // just renamed. The old entry's choice is the user's.
                if (old_it->contains("enabled")) (*new_it)["enabled"] = (*old_it)["enabled"];
                entries->erase(old_it);
                entry_notes.push_back("plugins.json: the " + old_file + " entry's choice moved to " +
                                      rename.to + "'s (" + rename.from + " was renamed " +
                                      rename.to + ")");
            } else {
                const std::string new_file =
                    std::string(rename.to) + old_file.substr(std::string(rename.from).size());
                (*old_it)["file"] = new_file;
                entry_notes.push_back("plugins.json: the " + old_file + " entry is now " +
                                      new_file + " (" + rename.from + " was renamed " +
                                      rename.to + ")");
            }
        }
    }
    if (entry_notes.empty()) return;
    try {
        const std::string text = JsonText(doc);
        if (!dry_run) {
            Backup(plugins_path);
            WriteText(plugins_path, text);
        }
        report.files.emplace_back(plugins_path, text);
        report.notes.insert(report.notes.end(), entry_notes.begin(), entry_notes.end());
    } catch (const std::exception& e) {
        report.errors.push_back(std::string(e.what()) + " -- plugins.json left unchanged");
    }
}

// A bundled client plugin's settings file was keyed by its module's stem
// (client-plugins.d/minimal_chat_view.json); the client reads it by the
// plugin's name (chat-view.json). A bundled module minimal_<x> is plugin <x>
// with '_' for '-' -- the build names them so -- and only a file beside such
// a module is renamed. A user plugin's file is not: its name is not known
// here. Never over an existing file.
void RenameClientPluginConfigs(const std::filesystem::path& config_dir,
                               const std::filesystem::path& bundled_dir, bool dry_run,
                               MigrationReport& report) {
    constexpr std::string_view kModulePrefix = "minimal_";
    const auto dir = config_dir / common::kClientPluginConfigDirName;
    std::vector<std::filesystem::path> named_for_modules;
    for (const auto& path : FilesWithExtension(dir, ".json")) {
        if (path.stem().string().rfind(kModulePrefix, 0) == 0) named_for_modules.push_back(path);
    }
    if (named_for_modules.empty()) return;
    std::set<std::string> modules;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(bundled_dir, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        const auto extension = it->path().extension();
        if (extension == ".so" || extension == ".dylib") modules.insert(it->path().stem().string());
    }
    if (ec) {
        // Said: a file that should be renamed would otherwise stay unread.
        report.notes.push_back(std::string(common::kClientPluginConfigDirName) +
                               ": not checked for files named for a module -- cannot read the "
                               "bundled client plugins at " + bundled_dir.string() + ": " +
                               ec.message());
        return;
    }
    for (const auto& path : named_for_modules) {
        const std::string stem = path.stem().string();
        if (!modules.count(stem)) continue;
        std::string name = stem.substr(kModulePrefix.size());
        std::replace(name.begin(), name.end(), '_', '-');
        const auto target = dir / (name + ".json");
        const std::string from = std::string(common::kClientPluginConfigDirName) + "/" +
                                 path.filename().string();
        const std::string to = std::string(common::kClientPluginConfigDirName) + "/" +
                               target.filename().string();
        // Anything at the target stops it, a symlink included -- dangling or
        // not: exists() follows a link and missed a dangling one, which the
        // rename then replaced.
        if (std::filesystem::exists(std::filesystem::symlink_status(target, ec))) {
            report.errors.push_back(from + ": " + to + " exists too -- merge the two by hand and "
                                    "remove " + from + " (the client reads only " + to + ")");
            continue;
        }
        // Listed with what it holds, as a rewrite is: the report's files are
        // every change, and the install's dry run reads them to decide.
        std::string text;
        try {
            text = ReadText(path);
        } catch (const std::exception& e) {
            report.errors.push_back(from + ": " + e.what());
            continue;
        }
        if (!dry_run) {
            std::filesystem::rename(path, target, ec);
            if (ec) {
                report.errors.push_back(from + ": cannot rename to " + to + ": " + ec.message());
                continue;
            }
        }
        report.files.emplace_back(target, std::move(text));
        report.notes.push_back(from + (dry_run ? " would be" : " was") + " renamed to " + to +
                               ": the client reads a plugin's settings by its name");
    }
}

// keybindings.json (the TUI's, in the same config dir): the actions a tab
// per unit of work removed. group.next / group.previous became member.next /
// member.previous (unless the file binds the new name already); the tab
// filters went with the flat tab list -- their entries go, their keys are
// free. The client warns at startup about any left over
// (src/client/keybindings.cpp RemovedActions, the same table). Key order and
// every other entry are kept as they are.
//
// A key is kept only when the user chose it. The install seeded the whole
// file from the 1.1 defaults, so a line still holding its 1.1 default is the
// default, not a choice -- and three of those (alt+left / alt+right on the
// group actions, alt+b on turn.background) are the prompt's word motion,
// which 1.2's defaults moved off: global actions dispatch before the prompt
// editor. Such a line takes the 1.2 default instead. turn.background kept its
// name, so its line is only changed in a file this step renames or removes
// something in -- a 1.1 file; in a 1.2 file alt+b there is a choice. A kept
// key that the file binds to another action as well, or that is word motion,
// is said, not changed.
std::optional<std::string> MigrateKeybindingsJson(const std::string& text,
                                                  std::vector<std::string>& notes) {
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return std::nullopt;
    Json doc;
    try {
        doc = Json::parse(text);
    } catch (const std::exception& e) {
        throw std::runtime_error("keybindings.json: " + std::string(e.what()));
    }
    if (!doc.is_object()) {
        throw std::runtime_error("keybindings.json: not a JSON object of action -> key");
    }
    // 1.1's default and 1.2's (src/client/keybindings.cpp DefaultBindings).
    struct Defaults {
        std::string old_key;
        std::string new_key;
    };
    struct Renamed {
        std::string to;
        Defaults defaults;
    };
    static const std::map<std::string, Renamed> kRenamed{
        {"group.next", {"member.next", {"alt+right", "alt+."}}},
        {"group.previous", {"member.previous", {"alt+left", "alt+,"}}},
    };
    static const std::map<std::string, Defaults> kDefaultMoved{
        {"turn.background", {"alt+b", "ctrl+alt+b"}},
    };
    static const std::set<std::string> kRemoved{"tab.filter_group", "tab.filter_agents"};
    // The prompt editor's word motion (macOS Option+arrow sends ESC b / ESC
    // f): a global binding on one of these takes the key from the prompt.
    static const std::set<std::string> kWordMotion{"alt+left", "alt+right", "alt+b", "alt+f"};
    // A `//` key is a comment (the TUI skips it): kept as it is, whatever it
    // holds.
    const auto comment = [](const std::string& key) { return key.rfind("//", 0) == 0; };
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        // The TUI refuses the whole file for a value that is not a key: not
        // this step's to guess at.
        if (!comment(it.key()) && !it.value().is_string()) {
            throw std::runtime_error("keybindings.json: the value for '" + it.key() +
                                     "' is not a string");
        }
    }
    const bool from_1_1 =
        std::any_of(kRenamed.begin(), kRenamed.end(),
                    [&](const auto& renamed) { return doc.contains(renamed.first); }) ||
        std::any_of(kRemoved.begin(), kRemoved.end(),
                    [&](const std::string& removed) { return doc.contains(removed); });
    if (!from_1_1) return std::nullopt;

    Json out = Json::object();
    std::set<std::string> written;   // the actions whose line this step set
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        const std::string& action = it.key();
        if (comment(action)) {
            out[action] = it.value();
            continue;
        }
        const std::string key = it.value().get<std::string>();
        if (const auto renamed = kRenamed.find(action); renamed != kRenamed.end()) {
            const std::string& to = renamed->second.to;
            const Defaults& defaults = renamed->second.defaults;
            if (doc.contains(to)) {
                notes.push_back("keybindings.json: '" + action + "' removed -- '" + to +
                                "', which replaced it, has its own entry already; '" + key +
                                "' is free");
                continue;
            }
            written.insert(to);
            if (key == defaults.old_key) {
                out[to] = defaults.new_key;
                notes.push_back("keybindings.json: '" + action + "' is now '" + to +
                                "' on its new default '" + defaults.new_key + "' ('" + key +
                                "', the old default, goes back to the prompt's word motion)");
                continue;
            }
            out[to] = key;
            notes.push_back("keybindings.json: '" + action + "' is now '" + to +
                            "' (its key '" + key + "' kept)");
            continue;
        }
        if (kRemoved.count(action) != 0) {
            notes.push_back("keybindings.json: '" + action +
                            "' removed (a tab is a unit of work now; no filter replaces it) -- '" +
                            key + "' is free");
            continue;
        }
        if (const auto moved = kDefaultMoved.find(action);
            moved != kDefaultMoved.end() && key == moved->second.old_key) {
            out[action] = moved->second.new_key;
            written.insert(action);
            notes.push_back("keybindings.json: '" + action + "' is on its new default '" +
                            moved->second.new_key + "' ('" + key +
                            "', the old default, goes back to the prompt's word motion)");
            continue;
        }
        out[action] = it.value();
    }
    // What this step set is free in the shipped keymap, not necessarily in
    // this file; a kept key may be word motion. Said, for the user to settle:
    // which key they meant is theirs to say.
    for (const auto& action : written) {
        const std::string key = out.at(action).get<std::string>();
        if (key.empty()) continue;
        if (kWordMotion.count(key) != 0) {
            notes.push_back("keybindings.json: '" + key + "' for '" + action +
                            "' is the prompt's word motion, which a global action takes from "
                            "the prompt -- rebind one to keep both");
        }
        for (auto other = out.begin(); other != out.end(); ++other) {
            if (other.key() == action || comment(other.key()) ||
                other.value().get<std::string>() != key) {
                continue;
            }
            // A pair this step set both of is said once.
            if (written.count(other.key()) != 0 && other.key() < action) continue;
            notes.push_back("keybindings.json: '" + key + "' for '" + action +
                            "' is bound to '" + other.key() +
                            "' too -- only one of them fires; rebind one");
        }
    }
    if (out == doc) return std::nullopt;
    return out.dump(2) + "\n";
}

}  // namespace

std::vector<std::string> SplitToolSuccessors(std::string_view name) {
    for (const auto& split : ToolSplits()) {
        if (split.from == name) return {split.to.begin(), split.to.end()};
    }
    return {};
}

MigrationReport MigrateConfig(const std::filesystem::path& config_dir,
                              const tools::PermissionModelRegistry& models, bool dry_run,
                              const std::filesystem::path& project_root,
                              const MigrationHost& host) {
    MigrationReport report;
    std::error_code ec;
    const PresetPluginOwners owners(host.tools_by_plugin);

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
            const auto text = MigrateProvidersJson(providers, notes);
            if (text) {
                if (!dry_run) {
                    Backup(providers_path);
                    WriteText(providers_path, *text);
                }
                report.files.emplace_back(providers_path, *text);
                report.notes.insert(report.notes.end(), notes.begin(), notes.end());
            }
            // On what the file holds after the rewrite, which may have
            // given an entry its dialect.
            NoteLocalDiscoveryWithoutDialect(text ? Json::parse(*text) : providers, report.notes);
        } catch (const std::exception& e) {
            report.errors.push_back(std::string(e.what()) + " -- providers.json left unchanged");
        }
    }

    // Before the permission half, which writes plugins.d/<plugin>.json under
    // each plugin's current name.
    MigratePluginRenames(config_dir, dry_run, report);
    // Before the tool-shape half below writes its backups, which would make
    // this config look migrated before. A preset the permission half is
    // about to rewrite is the same old config its backup will say next run.
    const bool migrated_before =
        MigratedBefore(config_dir) || HoldsPermissionEraPreset(config_dir);
    MigrateToolShapeSettings(config_dir, dry_run, report);

    if (host.plugins_loaded) {
        MigratePermissions(config_dir, models, owners, dry_run, migrated_before, report);
    } else {
        report.notes.push_back(
            "the permission migration was skipped: no plugin loaded, and it carries each rule "
            "onto the plugin that now governs it. permissions.json and the presets' "
            "permission-era keys are left as they are; fix what stopped the plugins loading "
            "and run --migrate-config again");
    }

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

    // --- decision-advisor: hazard questions for the single rubric -----------
    // Its files are no other half's.
    for (const auto& [path, label, rewrite] :
         {std::tuple{config_dir / "decision-advisor.json", "decision-advisor.json",
                     &MigrateDecisionAdvisorSeed},
          std::tuple{config_dir / "plugins.d" / "decision-advisor.json",
                     "plugins.d/decision-advisor.json", &MigrateDecisionAdvisorOverrides}}) {
        if (!std::filesystem::exists(path, ec)) continue;
        RewriteAfterPermissions(
            path, label,
            [&, rewrite](const std::string& text, std::vector<std::string>& notes) {
                Json doc;
                try {
                    doc = ParseJsonText(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error(std::string(label) + ": " + e.what());
                }
                return rewrite(doc, notes);
            },
            dry_run, report);
    }

    // --- coming from opencode ---------------------------------------------
    // After the permission half: it may have rewritten settings.json and the
    // presets, and this edits what it wrote.
    MigrateOpencode(config_dir, project_root, dry_run, report);

    // --- settings.json: the server lifetime keys ---------------------------
    // After the permission and opencode halves: they may have rewritten
    // settings.json, and this edits what they wrote.
    // A settings.json an earlier half refused stays as that half left it
    // (and its error says so): nothing is written over a refusal.
    const bool settings_refused =
        std::any_of(report.errors.begin(), report.errors.end(),
                    [](const std::string& error) { return error.starts_with("settings.json: "); });
    if (const auto settings_path = config_dir / "settings.json";
        !settings_refused && std::filesystem::exists(settings_path, ec)) {
        RewriteAfterPermissions(
            settings_path, "settings.json",
            [](const std::string& text, std::vector<std::string>& notes) {
                if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
                    return std::optional<std::string>();
                }
                Json doc;
                try {
                    doc = Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error("settings.json: " + std::string(e.what()));
                }
                return MigrateServerSettings(doc, notes);
            },
            dry_run, report,
            // The permission half, the opencode half, or both: these keys'
            // own conversion is what is missing from it.
            "the earlier conversions' rewrite, without its server keys converted");
    }

    // --- settings.json: compaction's section, context_contributors.disabled ---
    // After the server keys, on what they left: a refusal there (or earlier)
    // leaves the file as it is. Before the subagents half, which goes last.
    if (const auto settings_path = config_dir / "settings.json";
        std::none_of(report.errors.begin(), report.errors.end(),
                     [](const std::string& error) { return error.starts_with("settings.json: "); }) &&
        std::filesystem::exists(settings_path, ec)) {
        RewriteAfterPermissions(
            settings_path, "settings.json",
            [](const std::string& text, std::vector<std::string>& notes) {
                if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
                    return std::optional<std::string>();
                }
                Json doc;
                try {
                    doc = Json::parse(text);
                } catch (const std::exception& e) {
                    throw std::runtime_error("settings.json: " + std::string(e.what()));
                }
                return MigrateSettingsSections(doc, notes);
            },
            dry_run, report,
            "the earlier conversions' rewrite, without its memory section and "
            "context_contributors.disabled converted");
    }

    // --- subagents: settings, presets and hooks into the plugin's own ---------
    // After the server keys, for the same reason: it edits what they wrote.
    MigrateSubagents(config_dir, project_root, dry_run, report);

    // --- client-plugins.d: keyed by the plugin's name -----------------------
    if (!host.bundled_client_plugin_dir.empty()) {
        RenameClientPluginConfigs(config_dir, host.bundled_client_plugin_dir, dry_run, report);
    }

    // --- keybindings.json: the actions a tab per unit removed ----------------
    // Nothing above touches it.
    if (const auto keybindings = config_dir / "keybindings.json";
        std::filesystem::exists(keybindings, ec)) {
        RewriteAfterPermissions(keybindings, "keybindings.json", MigrateKeybindingsJson, dry_run,
                                report);
    }

    // --- 1.2's tool shapes: presets naming a split tool --------------------
    // Last: any half above may have rewritten a preset.
    MigrateToolShapePresets(config_dir, project_root, dry_run, report);

    // --- presets: one plugins map ------------------------------------------
    // After every half that writes the old shape (the permission half's
    // tools:/plugins: lists, the subagents half's tool_config), and the
    // tool-shape half's edits of tools: lists.
    MigratePresetPluginsMaps(config_dir, project_root, owners, dry_run, report);

    // --- presets: "//" keys, reported --------------------------------------
    // After every rewrite: the notes describe the files as they are left.
    NoteCommentKeyPresets(config_dir, project_root, report);
    return report;
}

}  // namespace minimal::startup
