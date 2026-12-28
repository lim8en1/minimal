#include "minimal/tools/permission_spec.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace minimal::tools {
namespace {

constexpr std::string_view kDefaultKey = "default";
constexpr std::string_view kAllowKey = "allow";
constexpr std::string_view kAskKey = "ask";
constexpr std::string_view kDenyKey = "deny";
constexpr std::string_view kOutsideKey = "out_of_workdir";

bool IsComment(std::string_view key) { return key.rfind("//", 0) == 0; }

[[noreturn]] void Fail(std::string_view where, const std::string& message) {
    throw std::runtime_error(std::string(where) + ": " + message);
}

PermissionMode ParseMode(const nlohmann::json& value, std::string_view where) {
    if (value.is_string()) {
        if (auto mode = mode_from_name(value.get<std::string>())) return *mode;
    }
    Fail(where, "expected \"allow\", \"ask\" or \"deny\", got " + value.dump());
}

std::vector<std::string> ParseGlobs(const nlohmann::json& value, std::string_view where) {
    std::vector<std::string> out;
    if (value.is_string() && !value.get<std::string>().empty()) {
        out.push_back(value.get<std::string>());
    } else if (value.is_array()) {
        for (const auto& item : value) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                Fail(where, "expected a list of non-empty glob strings, got " + value.dump());
            }
            out.push_back(item.get<std::string>());
        }
    } else {
        // An empty glob matches nothing: as `deny` it would silently replace
        // the spec's default denies with a dead pattern.
        Fail(where, "expected a non-empty glob or a list of globs, got " + value.dump());
    }
    return out;
}

// The keys a RuleKeys object takes. `patterns` false: only `default`.
RuleKeys ParseRuleKeys(const nlohmann::json& value, bool patterns, std::string_view where,
                       const std::function<bool(std::string_view, const nlohmann::json&)>& other) {
    RuleKeys keys;
    if (value.is_string()) {
        keys.mode = ParseMode(value, where);
        return keys;
    }
    if (!value.is_object()) Fail(where, "expected a mode or an object, got " + value.dump());
    for (const auto& [key, item] : value.items()) {
        if (IsComment(key)) continue;
        const std::string at = std::string(where) + "." + key;
        if (key == kDefaultKey) {
            keys.mode = ParseMode(item, at);
        } else if (key == kAllowKey || key == kAskKey || key == kDenyKey) {
            if (!patterns) Fail(at, "this takes no pattern rules -- only \"default\"");
            auto globs = ParseGlobs(item, at);
            (key == kAllowKey ? keys.allow : key == kAskKey ? keys.ask : keys.deny) =
                std::move(globs);
        } else if (!other || !other(key, item)) {
            Fail(at, "unknown key");
        }
    }
    return keys;
}

const ToolPermissionSpec* FindTool(const PermissionSpec& spec, std::string_view tool) {
    for (const auto& entry : spec.tools) {
        if (entry.tool == tool) return &entry;
    }
    return nullptr;
}

std::string ToolList(const PermissionSpec& spec) {
    std::string out;
    for (const auto& entry : spec.tools) out += (out.empty() ? "" : ", ") + entry.tool;
    return out;
}

ToolSliceKeys ParseToolSlice(const ToolPermissionSpec& tool, const nlohmann::json& value,
                             std::string_view where) {
    ToolSliceKeys out;
    out.call = ParseRuleKeys(value, tool.patterns != PatternSubjectKind::kNone, where,
                             [&](std::string_view key, const nlohmann::json& item) {
                                 if (key != kOutsideKey) return false;
                                 const std::string at = std::string(where) + "." + std::string(key);
                                 if (!tool.path_confined) {
                                     Fail(at, "'" + tool.tool + "' takes no path");
                                 }
                                 out.outside = ParseRuleKeys(item, true, at, nullptr);
                                 return true;
                             });
    return out;
}

}  // namespace

StandardSlice ParseStandardSlice(const PermissionSpec& spec, const nlohmann::json& slice,
                                 std::string_view where) {
    StandardSlice out;
    if (slice.is_null()) return out;
    const bool any_patterns = std::any_of(spec.tools.begin(), spec.tools.end(), [](const auto& t) {
        return t.patterns != PatternSubjectKind::kNone;
    });
    const bool any_path = std::any_of(spec.tools.begin(), spec.tools.end(),
                                      [](const auto& t) { return t.path_confined; });
    out.plugin.call = ParseRuleKeys(
        slice, any_patterns, where, [&](std::string_view key, const nlohmann::json& item) {
            const std::string at = std::string(where) + "." + std::string(key);
            if (key == kOutsideKey) {
                if (!any_path) Fail(at, "no tool of this plugin takes a path");
                out.plugin.outside = ParseRuleKeys(item, true, at, nullptr);
                return true;
            }
            const ToolPermissionSpec* tool = FindTool(spec, key);
            if (tool == nullptr) {
                Fail(at, "unknown key (expected default, allow, ask, deny, out_of_workdir"
                         " or a tool: " + ToolList(spec) + ")");
            }
            out.tools[std::string(key)] = ParseToolSlice(*tool, item, at);
            return true;
        });
    return out;
}

namespace {

void AddPatterns(std::vector<PermissionPatternRule>& out,
                 const std::optional<std::vector<std::string>>& globs, PermissionMode mode) {
    if (!globs) return;
    for (const auto& glob : *globs) out.push_back(PermissionPatternRule{glob, mode});
}

// One rule (the call, or the outside fold) resolved over `layers`, most
// specific first; `mode` and `deny` fall back to the spec's defaults.
ModeRule Resolve(const std::vector<std::pair<const RuleKeys*, std::string_view>>& layers,
                 PermissionMode default_mode, const std::vector<std::string>& default_deny,
                 std::string_view default_source) {
    ModeRule rule;
    rule.mode = default_mode;
    rule.source = std::string(default_source);
    for (const auto& [keys, source] : layers) {
        if (keys->mode) {
            rule.mode = *keys->mode;
            rule.source = std::string(source);
            break;
        }
    }
    auto pick = [&](auto member) -> std::optional<std::vector<std::string>> {
        for (const auto& [keys, source] : layers) {
            if (keys->*member) return keys->*member;
        }
        return std::nullopt;
    };
    AddPatterns(rule.patterns, pick(&RuleKeys::allow), PermissionMode::AlwaysAllow);
    AddPatterns(rule.patterns, pick(&RuleKeys::ask), PermissionMode::Ask);
    const auto deny = pick(&RuleKeys::deny);
    AddPatterns(rule.patterns, deny ? deny : std::optional(default_deny),
                PermissionMode::AlwaysDeny);
    return rule;
}

}  // namespace

std::unordered_map<std::string, ToolRule> ResolveSpec(const PermissionSpec& spec,
                                                      std::string_view plugin,
                                                      const StandardSlice* operator_slice,
                                                      const StandardSlice* preset_slice) {
    const std::string default_source = std::string(plugin) + " default";
    const std::string operator_source = "plugins.d/" + std::string(plugin) + ".json";
    std::unordered_map<std::string, ToolRule> out;
    for (const auto& tool : spec.tools) {
        // Most specific first: preset tool, preset plugin, operator tool,
        // operator plugin.
        std::vector<std::pair<const ToolSliceKeys*, std::string_view>> layers;
        // `out_of_workdir` candidates, in the same order. A refining rule
        // takes the plugin-level one too, in its own layer's place: it is the
        // plugin's only path rule (the sibling it refines has none). Consulting the
        // plugin level only after every tool-level entry let an operator's
        // tool-level key beat a preset's plugin-level one.
        std::vector<std::pair<const RuleKeys*, std::string_view>> outside_layers;
        auto add = [&](const StandardSlice* slice, std::string_view source) {
            if (slice == nullptr) return;
            if (auto it = slice->tools.find(tool.tool); it != slice->tools.end()) {
                layers.emplace_back(&it->second, source);
                if (it->second.outside) outside_layers.emplace_back(&*it->second.outside, source);
            }
            // A refining rule's plugin-level keys are its sibling's (mode_of),
            // and so are a rule's that takes its own keys only.
            if (tool.mode_of.empty() && !tool.own_keys_only) {
                layers.emplace_back(&slice->plugin, source);
            }
            if (slice->plugin.outside) outside_layers.emplace_back(&*slice->plugin.outside, source);
        };
        add(preset_slice, "preset");
        add(operator_slice, operator_source);

        std::vector<std::pair<const RuleKeys*, std::string_view>> call;
        for (const auto& [keys, source] : layers) call.emplace_back(&keys->call, source);
        ToolRule rule;
        rule.call = Resolve(call, tool.mode, tool.deny, default_source);
        if (tool.patterns == PatternSubjectKind::kNone) rule.call.patterns.clear();
        rule.staged = tool.patterns == PatternSubjectKind::kCommand;
        rule.brief_note = tool.brief_note;
        if (tool.path_confined) {
            // `out_of_workdir` is one key: the first layer that sets it wins whole.
            const RuleKeys* outside = nullptr;
            std::string_view source = default_source;
            if (!outside_layers.empty()) std::tie(outside, source) = outside_layers.front();
            const RuleKeys none;
            std::vector<std::pair<const RuleKeys*, std::string_view>> one{
                {outside != nullptr ? outside : &none, source}};
            rule.outside = Resolve(one, tool.out_of_workdir.value_or(spec.out_of_workdir), {},
                                   default_source);
            if (!tool.mode_of.empty() && (outside == nullptr || !outside->mode)) {
                rule.outside->source.clear();  // inherits below
            }
        }
        const bool own_mode = std::any_of(call.begin(), call.end(),
                                          [](const auto& layer) { return layer.first->mode; });
        if (!tool.mode_of.empty() && !own_mode) rule.call.source.clear();  // inherits below
        out.emplace(tool.tool, std::move(rule));
    }
    // A refining rule with no mode of its own answers its sibling's mode, in
    // the sibling's words.
    for (const auto& tool : spec.tools) {
        if (tool.mode_of.empty()) continue;
        const auto sibling = out.find(tool.mode_of);
        if (sibling == out.end()) continue;
        ToolRule& rule = out.at(tool.tool);
        if (rule.call.source.empty()) {
            rule.call.mode = sibling->second.call.mode;
            rule.call.source = sibling->second.call.source;
        }
        // Outside the project it is a write there, as for the write tool:
        // never looser than the spec's `out_of_workdir`, whatever the sibling
        // allows -- a sibling allowed outright must not let a write outside
        // the project through unasked --
        // nor looser than the sibling itself.
        if (rule.outside && rule.outside->source.empty()) {
            const PermissionMode own = rule.outside->mode;
            if (sibling->second.call.mode < own) {
                rule.outside->mode = sibling->second.call.mode;
                rule.outside->source = sibling->second.call.source;
            } else {
                rule.outside->source = default_source;
            }
        }
    }
    return out;
}

namespace {

nlohmann::json DefaultsOf(const ToolPermissionSpec& tool) {
    if (tool.deny.empty() && !tool.out_of_workdir) return std::string(mode_name(tool.mode));
    nlohmann::json out{{std::string(kDefaultKey), std::string(mode_name(tool.mode))}};
    if (!tool.deny.empty()) out[std::string(kDenyKey)] = tool.deny;
    if (tool.out_of_workdir) {
        out[std::string(kOutsideKey)] = std::string(mode_name(*tool.out_of_workdir));
    }
    return out;
}

std::string SubjectText(PatternSubjectKind kind) {
    switch (kind) {
        case PatternSubjectKind::kPath: return "patterns match the path";
        case PatternSubjectKind::kCommand: return "patterns match each command";
        case PatternSubjectKind::kNone: break;
    }
    return "no patterns";
}

}  // namespace

nlohmann::json DescribeStandardSlice(const PermissionSpec& spec) {
    nlohmann::json defaults = nlohmann::json::object();
    std::string doc =
        "Permission defaults for this plugin's tools; a preset's `plugins:` entry overrides "
        "them. Keys: default, allow, ask, deny (pattern lists), out_of_workdir, or a tool name "
        "with the same keys. Tools:";
    bool any_path = false;
    for (const auto& tool : spec.tools) {
        defaults[tool.tool] = DefaultsOf(tool);
        doc += " " + tool.tool + " (" + SubjectText(tool.patterns) + ")";
        any_path = any_path || tool.path_confined;
    }
    if (any_path) defaults[std::string(kOutsideKey)] = std::string(mode_name(spec.out_of_workdir));
    return nlohmann::json{{"path", "permissions"},
                          {"type", "json"},
                          {"default", std::move(defaults)},
                          {"doc", std::move(doc)},
                          {"apply", "restart"}};
}

std::vector<std::string> DescribeRules(const std::unordered_map<std::string, ToolRule>& rules) {
    std::vector<std::string> keys;
    for (const auto& [key, _] : rules) keys.push_back(key);
    std::sort(keys.begin(), keys.end());
    std::vector<std::string> out;
    for (const auto& key : keys) {
        const ToolRule& rule = rules.at(key);
        std::string line = key + "=" + std::string(mode_name(rule.call.mode)) + " (" +
                           rule.call.source + ")";
        for (const auto& pattern : rule.call.patterns) {
            line += ", `" + pattern.glob + "`=" + std::string(mode_name(pattern.mode));
        }
        if (rule.outside) {
            line += "; outside the project=" + std::string(mode_name(rule.outside->mode)) + " (" +
                    rule.outside->source + ")";
            for (const auto& pattern : rule.outside->patterns) {
                line += ", `" + pattern.glob + "`=" + std::string(mode_name(pattern.mode));
            }
        }
        out.push_back(std::move(line));
    }
    return out;
}

}  // namespace minimal::tools
