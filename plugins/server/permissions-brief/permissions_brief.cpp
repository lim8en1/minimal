#include "permissions_brief.hpp"

#include <algorithm>
#include <optional>

#include "minimal/tools/permission_model.hpp"
#include "minimal/tools/permission_model_util.hpp"

namespace minimal::permissions_brief {
namespace {

using tools::ModeRule;
using tools::ModelRuleEntry;
using tools::ModelRules;
using tools::PermissionMode;
using tools::PermissionPatternRule;
using tools::PermissionPolicy;
using tools::ToolRule;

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

// What a rule's patterns match, in the lines' words.
std::string SubjectsOf(const ToolRule& rule) {
    return rule.outside ? "paths" : rule.staged ? "commands" : "inputs";
}

std::vector<std::string> SortedUnique(std::vector<std::string> keys) {
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

// A listed rule's note, kept once however many listed rules carry it.
void AddNote(std::vector<std::string>& notes, const std::string& note) {
    if (note.empty() || std::find(notes.begin(), notes.end(), note) != notes.end()) return;
    notes.push_back(note);
}

// A reads-only rule's outside default is lifted in the read roots plugins
// contribute (ToolExecutor): without this, a line saying reads outside the
// project are denied contradicts the skill or memory file the session reads.
constexpr const char* kReadRootNote =
    "Outside the project, a tool that only reads may still read where this session's own "
    "skills and memory are kept; its patterns still apply there.";

// Notes the reads-only exemption where the brief says the rule's outside
// default refuses reads its call rule would let through -- the only case
// where the exemption changes the answer (a denied call stays denied in a
// read root too).
void AddReadRootNote(std::vector<std::string>& notes, const ToolRule& rule, bool call_allows,
                     bool outside_refuses) {
    if (rule.reads_only && call_allows && outside_refuses) AddNote(notes, kReadRootNote);
}

// Whether a call rule lets anything through under `denying` (the mode that
// refuses): a mode other than it, or a pattern that is -- an allow pattern
// passes a denying default (`default: ask, allow: ["**"]`).
bool CallAllows(const ModeRule& call, PermissionMode denying) {
    if (call.mode != denying && call.mode != PermissionMode::AlwaysDeny) return true;
    return std::any_of(call.patterns.begin(), call.patterns.end(), [denying](const auto& p) {
        return p.mode != denying && p.mode != PermissionMode::AlwaysDeny;
    });
}

// The paragraphs after the lines: the listed rules' notes, then the caveat.
std::string Tail(const std::vector<std::string>& notes, bool narrowed) {
    std::string out;
    for (const auto& note : notes) out += "\n" + note + "\n";
    if (narrowed) {
        out += "\nRules set above this session may deny more than these say.\n";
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

// Said once, before the first model line: the `<subject>=<mode>` notation
// is not self-evident next to the worded tool lines.
constexpr const char* kModelRulesLegend =
    "In a line of `<name>=<mode>` entries, the mode is the rule for whatever the name matches "
    "(`*` matches anything; the most specific name wins).\n";

class PermissionsBrief final : public agent::ContextContributor {
public:
    std::optional<agent::ContextSection> Contribute(const agent::ContextRequest& request) override {
        if (request.permission_policy == nullptr || request.permission_models == nullptr) {
            return std::nullopt;
        }
        const tools::ModelFacingRules rules =
            tools::RulesForModel(*request.permission_models, request.tool_keys);
        // Allow-only leaves the model alone with the rules: all of them.
        // Elsewhere an ask reaches a human (or bypass approves it), so what
        // the model cannot learn by asking is only what is denied outright.
        std::string body =
            request.run_mode == tools::PermissionRunMode::AllowOnly
                ? DescribeAllowOnly(*request.permission_policy, rules.spec_keys,
                                    rules.model_rules, request.permissions_narrowed,
                                    rules.undescribed_keys)
                : DescribeDenied(*request.permission_policy, rules.spec_keys, rules.model_rules,
                                 request.permissions_narrowed);
        if (body.empty()) return std::nullopt;
        return agent::ContextSection{"Permissions", std::move(body), ""};
    }
};

}  // namespace

std::string RenderModelRules(const ModelRules& rules) {
    std::string out = rules.scope.empty() ? std::string() : rules.scope + ": ";
    for (std::size_t i = 0; i < rules.entries.size(); ++i) {
        const ModelRuleEntry& entry = rules.entries[i];
        if (i > 0) out += ", ";
        out += entry.subject + "=" + std::string(tools::mode_name(entry.mode));
        if (!entry.note.empty()) out += " (" + entry.note + ")";
    }
    return out;
}

std::string DescribeAllowOnly(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                              const std::vector<ModelRules>& models, bool narrowed,
                              const std::vector<std::string>& undescribed) {
    // Nothing to list: no section promising "the rules below".
    if (keys.empty() && undescribed.empty() && models.empty()) return {};
    std::string out =
        "No one can answer a permission prompt in this session, so every tool call is allowed "
        "or denied by the rules below. A denied call stays denied however it is rephrased: "
        "work within these rules, or say what they keep you from doing.\n\n";
    std::vector<std::string> notes;
    for (const auto& key : SortedUnique(keys)) {
        const auto it = policy.tools.find(key);
        if (it == policy.tools.end()) {
            out += "- `" + key + "`: denied\n";
            continue;
        }
        const ToolRule& rule = it->second;
        AddNote(notes, rule.brief_note.allow_only);
        // Ask is deny here: the outside default refuses unless it allows.
        AddReadRootNote(notes, rule, CallAllows(rule.call, PermissionMode::Ask),
                        rule.outside && rule.outside->mode != PermissionMode::AlwaysAllow);
        const std::string subjects = SubjectsOf(rule);
        out += "- `" + key + "`: " + AllowOnlyText(rule.call, subjects);
        if (rule.outside) out += "; outside the project: " + AllowOnlyText(*rule.outside, subjects);
        out += "\n";
    }
    // A tool whose rules cannot be listed still gets its line: the intro
    // promises every call is covered.
    for (const auto& key : SortedUnique(undescribed)) {
        out += "- `" + key + "`: decided per call by rules not listed here; a call may be "
               "denied\n";
    }
    if (!models.empty()) out += "\n" + std::string(kModelRulesLegend);
    for (const auto& rules : models) {
        out += "- " + RenderModelRules(rules) + " (ask counts as denied)\n";
    }
    return out + Tail(notes, narrowed);
}

std::string DescribeDenied(const PermissionPolicy& policy, const std::vector<std::string>& keys,
                           const std::vector<ModelRules>& models, bool narrowed) {
    std::string lines;
    std::vector<std::string> notes;
    for (const auto& key : SortedUnique(keys)) {
        const auto it = policy.tools.find(key);
        if (it == policy.tools.end()) continue;  // no rule: it asks
        const ToolRule& rule = it->second;
        const std::string subjects = SubjectsOf(rule);
        const auto call = DeniedText(rule.call, subjects);
        const auto outside = rule.outside ? DeniedText(*rule.outside, subjects) : std::nullopt;
        if (!call && !outside) continue;
        AddNote(notes, rule.brief_note.denied);
        AddReadRootNote(notes, rule, CallAllows(rule.call, PermissionMode::AlwaysDeny),
                        rule.outside && rule.outside->mode == PermissionMode::AlwaysDeny);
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
    return out + Tail(notes, narrowed);
}

std::shared_ptr<agent::ContextContributor> MakePermissionsBriefContributor() {
    return std::make_shared<PermissionsBrief>();
}

}  // namespace minimal::permissions_brief
