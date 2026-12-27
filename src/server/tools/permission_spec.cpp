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
        // plugin's only path rule (bash has none of its own). Consulting the
        // plugin level only after every tool-level entry let an operator's
        // tool-level key beat a preset's plugin-level one.
        std::vector<std::pair<const RuleKeys*, std::string_view>> outside_layers;
        auto add = [&](const StandardSlice* slice, std::string_view source) {
            if (slice == nullptr) return;
            if (auto it = slice->tools.find(tool.tool); it != slice->tools.end()) {
                layers.emplace_back(&it->second, source);
                if (it->second.outside) outside_layers.emplace_back(&*it->second.outside, source);
            }
            // A refining rule's plugin-level keys are its sibling's (mode_of).
            if (tool.mode_of.empty()) layers.emplace_back(&slice->plugin, source);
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
        if (tool.path_confined) {
            // `out_of_workdir` is one key: the first layer that sets it wins whole.
            const RuleKeys* outside = nullptr;
            std::string_view source = default_source;
            if (!outside_layers.empty()) std::tie(outside, source) = outside_layers.front();
            const RuleKeys none;
            std::vector<std::pair<const RuleKeys*, std::string_view>> one{
                {outside != nullptr ? outside : &none, source}};
            rule.outside = Resolve(one, spec.out_of_workdir, {}, default_source);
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
        // allows -- `bash: allow` must not let `> /etc/x` through unasked --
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
    if (tool.deny.empty()) return std::string(mode_name(tool.mode));
    return nlohmann::json{{std::string(kDefaultKey), std::string(mode_name(tool.mode))},
                          {std::string(kDenyKey), tool.deny}};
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

namespace {

// The patterns of one mode, as a list: `a`, `b`. `allowing`: the allow
// patterns, else the rest -- or, given `only`, the rest of that mode alone.
std::string GlobList(const std::vector<PermissionPatternRule>& patterns, bool allowing,
                     std::optional<PermissionMode> only = std::nullopt) {
    std::string out;
    for (const auto& pattern : patterns) {
        if ((pattern.mode == PermissionMode::AlwaysAllow) != allowing) continue;
        if (only && pattern.mode != *only) continue;
        if (!out.empty()) out += ", ";
        out += "`" + pattern.glob + "`";
    }
    return out;
}

// One rule under AllowOnly: Ask is Deny, a matching deny wins, and an allow
// pattern is the only way past a denying mode.
std::string AllowOnlyText(const ModeRule& rule, const std::string& subjects) {
    const std::string allowed = GlobList(rule.patterns, true);
    const std::string denied = GlobList(rule.patterns, false);
    if (rule.mode == PermissionMode::AlwaysAllow) {
        return denied.empty() ? "allowed" : "allowed, except " + subjects + " matching " + denied;
    }
    if (allowed.empty()) return "denied";
    std::string out = "only " + subjects + " matching " + allowed;
    if (!denied.empty()) out += ", never " + denied;
    return out;
}

// Said once, before the first model line: the `<subject>=<mode>` notation
// is not self-evident next to the worded tool lines.
constexpr const char* kModelRulesLegend =
    "In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches "
    "(`*` matches anything; the most specific name wins).\n";

}  // namespace

std::string RenderModelRules(const ModelRules& rules) {
    std::string out = rules.scope.empty() ? std::string() : rules.scope + ": ";
    for (std::size_t i = 0; i < rules.entries.size(); ++i) {
        const ModelRuleEntry& entry = rules.entries[i];
        if (i > 0) out += ", ";
        out += entry.subject + "=" + std::string(mode_name(entry.mode));
        if (!entry.note.empty()) out += " (" + entry.note + ")";
    }
    return out;
}

std::string DescribeAllowOnly(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                              const std::vector<ModelRules>& models, bool narrowed) {
    std::string out =
        "No one can answer a permission prompt in this session, so every tool call is allowed "
        "or denied by the rules below. A denied call stays denied however it is rephrased: "
        "work within these rules, or say what they keep you from doing.\n\n";
    bool any_staged = false;
    std::vector<std::string> sorted = keys;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    for (const auto& key : sorted) {
        const auto it = policy.tools.find(key);
        if (it == policy.tools.end()) {
            out += "- `" + key + "`: denied\n";
            continue;
        }
        const ToolRule& rule = it->second;
        any_staged = any_staged || rule.staged;
        const std::string subjects = rule.outside ? "paths" : rule.staged ? "commands" : "inputs";
        out += "- `" + key + "`: " + AllowOnlyText(rule.call, subjects);
        if (rule.outside) out += "; outside the project: " + AllowOnlyText(*rule.outside, subjects);
        out += "\n";
    }
    if (!models.empty()) out += "\n" + std::string(kModelRulesLegend);
    for (const auto& rules : models) {
        out += "- " + RenderModelRules(rules) + " (ask counts as denied)\n";
    }
    if (any_staged) {
        out += "\nA shell command is allowed only when every command in it matches an allowed "
               "pattern: each part of a pipeline or of a `&&`, `||` or `;` list, and each "
               "`$(...)` or backtick substitution (backticks inside double quotes included). A "
               "variable set in front of a command (`VAR=x cmd`) is part of that command, so "
               "`VAR=x git diff` does not match `git diff *`, and `export VAR=x` is a command of "
               "its own. A redirect into a file (`>`, `>>`, `&>`) is a write: its target path must also be "
               "allowed by the shell's redirect rule above. A target the shell computes "
               "(`> $OUT`, `> ~/x`), a redirect after a `cd` in the same command, a redirect "
               "from a file (`< f`), and a command that cannot be read in full (`eval`, a "
               "command held in a variable) are denied.\n";
    }
    if (narrowed) {
        out += "\nRules set above this session (the operator's for a project preset, the parent "
               "session's for a subagent) may deny more than these say.\n";
    }
    return out;
}

namespace {

// One rule where an ask reaches a human: only what no answer can approve.
// A denying mode is denied but for its allow and ask patterns; any other
// mode is denied only where a deny pattern wins. Nothing denied: nullopt.
std::optional<std::string> DeniedText(const ModeRule& rule, const std::string& subjects) {
    const std::string denied = GlobList(rule.patterns, false, PermissionMode::AlwaysDeny);
    if (rule.mode == PermissionMode::AlwaysDeny) {
        std::string excepted = GlobList(rule.patterns, true);
        const std::string asked = GlobList(rule.patterns, false, PermissionMode::Ask);
        if (!asked.empty()) excepted += (excepted.empty() ? "" : ", ") + asked;
        if (excepted.empty()) return "denied";
        std::string out = "denied, except " + subjects + " matching " + excepted;
        if (!denied.empty()) out += " (never " + denied + ")";
        return out;
    }
    if (denied.empty()) return std::nullopt;
    return subjects + " matching " + denied;
}

}  // namespace

std::string DescribeDenied(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                           const std::vector<ModelRules>& models, bool narrowed) {
    std::string lines;
    bool any_staged = false;
    std::vector<std::string> sorted = keys;
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    for (const auto& key : sorted) {
        const auto it = policy.tools.find(key);
        if (it == policy.tools.end()) continue;  // no rule: it asks
        const ToolRule& rule = it->second;
        const std::string subjects = rule.outside ? "paths" : rule.staged ? "commands" : "inputs";
        const auto call = DeniedText(rule.call, subjects);
        const auto outside = rule.outside ? DeniedText(*rule.outside, subjects) : std::nullopt;
        if (!call && !outside) continue;
        any_staged = any_staged || rule.staged;
        lines += "- `" + key + "`: ";
        if (call) lines += *call;
        if (call && outside) lines += "; ";
        if (outside) lines += "outside the project: " + *outside;
        lines += "\n";
    }
    // A model's line is its whole rule; only one with an entry the gate
    // denies belongs here -- decided on the mode, not on how it is worded.
    std::vector<std::string> denying_models;
    for (const auto& rules : models) {
        const bool denies =
            std::any_of(rules.entries.begin(), rules.entries.end(), [](const auto& entry) {
                return entry.mode == PermissionMode::AlwaysDeny;
            });
        if (denies) denying_models.push_back(RenderModelRules(rules));
    }
    if (lines.empty() && denying_models.empty()) return {};

    std::string out =
        "These tool calls are denied by rule, and no prompt can approve them: a denied call "
        "stays denied however it is rephrased. Work within them, or say what they keep you "
        "from doing. Calls not listed may run or be put to the user.\n\n";
    out += lines;
    if (!denying_models.empty()) {
        out += (lines.empty() ? "" : "\n") + std::string(kModelRulesLegend);
    }
    for (const auto& line : denying_models) out += "- " + line + "\n";
    if (any_staged) {
        out += "\nShell rules are checked against each command in a pipeline or a `&&`, `||` "
               "or `;` list and each `$(...)` or backtick substitution: a denied pattern on any "
               "part denies the whole command, and an exception holds only when every part "
               "matches it.\n";
    }
    if (narrowed) {
        out += "\nRules set above this session (the operator's for a project preset, the parent "
               "session's for a subagent) may deny more than these say.\n";
    }
    return out;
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
