#include "minimal/tools/permission.hpp"

#include <algorithm>
#include <cstddef>

#include "minimal/tools/pattern_match.hpp"

namespace minimal::tools {

namespace {

template <typename Enum>
struct Spelling {
    Enum value;
    std::string_view name;
};

constexpr Spelling<PermissionMode> kModeNames[] = {
    {PermissionMode::AlwaysAllow, "allow"},
    {PermissionMode::Ask, "ask"},
    {PermissionMode::AlwaysDeny, "deny"},
};
constexpr Spelling<PermissionRunMode> kRunModeNames[] = {
    {PermissionRunMode::Normal, "normal"},
    {PermissionRunMode::Bypass, "bypass"},
    {PermissionRunMode::AllowOnly, "allow-only"},
};

// Every enumerator has a row, so the fallback is unreachable for a valid
// value; it names the first row rather than returning an empty string.
template <typename Enum, std::size_t N>
std::string_view NameOf(const Spelling<Enum> (&table)[N], Enum value) {
    for (const auto& row : table) {
        if (row.value == value) return row.name;
    }
    return table[0].name;
}

template <typename Enum, std::size_t N>
std::optional<Enum> ValueOf(const Spelling<Enum> (&table)[N], std::string_view name) {
    for (const auto& row : table) {
        if (row.name == name) return row.value;
    }
    return std::nullopt;
}

template <typename Enum, std::size_t N>
std::vector<std::string_view> NamesOf(const Spelling<Enum> (&table)[N]) {
    std::vector<std::string_view> out;
    for (const auto& row : table) out.push_back(row.name);
    return out;
}

}  // namespace

std::vector<std::string_view> mode_names() { return NamesOf(kModeNames); }
std::vector<std::string_view> run_mode_names() { return NamesOf(kRunModeNames); }

std::string_view mode_name(PermissionMode mode) { return NameOf(kModeNames, mode); }
std::optional<PermissionMode> mode_from_name(std::string_view name) {
    return ValueOf(kModeNames, name);
}
std::string_view run_mode_name(PermissionRunMode mode) { return NameOf(kRunModeNames, mode); }
std::optional<PermissionRunMode> run_mode_from_name(std::string_view name) {
    return ValueOf(kRunModeNames, name);
}

std::string rule_text(std::string_view where, std::string_view key, PermissionMode mode) {
    std::string out(where);
    out += ": ";
    out += key;
    out += '=';
    out += mode_name(mode);
    return out;
}

std::string model_rule_text(std::string_view subject, PermissionMode mode) {
    switch (mode) {
        case PermissionMode::AlwaysAllow: return "a rule allows " + std::string(subject);
        case PermissionMode::Ask: return "a rule asks the user about " + std::string(subject);
        case PermissionMode::AlwaysDeny: break;
    }
    return "a rule denies " + std::string(subject);
}

namespace {

// Literal characters in a glob: what "more specific" means. An escaped
// character counts as one literal; wildcards count as nothing.
std::size_t Specificity(std::string_view glob) {
    std::size_t literal = 0;
    for (std::size_t i = 0; i < glob.size(); ++i) {
        if (glob[i] == '\\' && i + 1 < glob.size()) {
            ++literal;
            ++i;
        } else if (glob[i] != '*' && glob[i] != '?') {
            ++literal;
        }
    }
    return literal;
}

std::string AsciiLower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool HasAsciiUpper(std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
}

// Whether `rule` matches `subject`. On a path, a deny -- and an ask, where
// `fold_ask` says the rule's own mode is not deny -- also matches with ASCII
// case folded on both sides: a case-insensitive filesystem (the macOS and
// Windows defaults) opens `.env` for `.ENV`, and confinement keeps the case
// the call typed, so a dotenv deny matched byte-exactly let the secrets
// through. Restrictive-only: an allow matches as written, since folding
// could only widen it, and so does an ask under a deny default, which a
// folded match would turn into an ask that bypass approves. On a
// case-sensitive filesystem the cost is a refusal of a file that differs
// from a denied one only in case.
//
// On a path, `dir/**` covers `dir` itself too: an allow of `/tmp/**` that
// refused `ls /tmp`, or a deny of `**/.git/**` that let the directory be
// listed, said less than it was written to.
bool PathGlobMatch(std::string_view glob, std::string_view subject, bool slash_terminates) {
    if (GlobMatch(glob, subject, slash_terminates)) return true;
    return slash_terminates && glob.ends_with("/**") && glob.size() > 3 &&
           GlobMatch(glob.substr(0, glob.size() - 3), subject, slash_terminates);
}

bool RuleMatches(const PermissionPatternRule& rule, const std::string& subject,
                 bool slash_terminates, bool fold_ask) {
    if (PathGlobMatch(rule.glob, subject, slash_terminates)) return true;
    if (!slash_terminates || rule.mode == PermissionMode::AlwaysAllow) return false;
    if (rule.mode == PermissionMode::Ask && !fold_ask) return false;
    if (!HasAsciiUpper(subject) && !HasAsciiUpper(rule.glob)) return false;
    return PathGlobMatch(AsciiLower(rule.glob), AsciiLower(subject), slash_terminates);
}

// A matching glob's specificity for this subject. `dir/**` matching `dir`
// itself (PathGlobMatch) scores as `dir`: its `/` matched nothing, and
// counted, an allow `x/**` outranked an ask `x` on `x`, a tie the stricter
// mode wins.
std::size_t MatchSpecificity(std::string_view glob, std::string_view subject,
                             bool slash_terminates) {
    const std::size_t score = Specificity(glob);
    if (!slash_terminates || !glob.ends_with("/**") || glob.size() <= 3) return score;
    const bool direct = GlobMatch(glob, subject, true) ||
                        GlobMatch(AsciiLower(glob), AsciiLower(subject), true);
    return direct ? score : score - 1;
}

// The winner among the rules matching `subject`: any matching deny wins;
// otherwise the most specific match (ties: stricter). `allow_competes` false:
// a subject no allow rule may vouch for, where an allow is not a match at all
// -- were it one, a more specific allow would outrank the ask that matches
// and the call would fall to the rule's default, so an inert allow widened.
const PermissionPatternRule* Winner(const std::vector<PermissionPatternRule>& rules,
                                    const std::string& subject, bool slash_terminates,
                                    bool fold_ask, bool allow_competes) {
    const PermissionPatternRule* best = nullptr;
    // best's score, computed once it is first compared: rescoring the
    // incumbent for every later match made the walk quadratic in globs.
    std::optional<std::size_t> best_score;
    for (const auto& rule : rules) {
        if (!allow_competes && rule.mode == PermissionMode::AlwaysAllow) continue;
        if (!RuleMatches(rule, subject, slash_terminates, fold_ask)) continue;
        if (best == nullptr) {
            best = &rule;
            continue;
        }
        const bool best_denies = best->mode == PermissionMode::AlwaysDeny;
        const bool rule_denies = rule.mode == PermissionMode::AlwaysDeny;
        if (best_denies != rule_denies) {
            if (rule_denies) {
                best = &rule;
                best_score.reset();
            }
            continue;
        }
        const auto rule_score = MatchSpecificity(rule.glob, subject, slash_terminates);
        if (!best_score) best_score = MatchSpecificity(best->glob, subject, slash_terminates);
        if (rule_score > *best_score || (rule_score == *best_score && rule.mode < best->mode)) {
            best = &rule;
            best_score = rule_score;
        }
    }
    return best;
}

std::string Quote(std::string_view glob, PermissionMode mode) {
    return "pattern `" + std::string(glob) + "`=" + std::string(mode_name(mode));
}

// One ModeRule against one subject set. `key` names the rule in the
// operator's explanation ("preset: bash=deny"), `model_subject` in the
// model's ("a rule denies `bash`"). Past the rule's own mode the two agree:
// a pattern is the rule's content, not where it is written.
PermissionMode Evaluate(const ModeRule& rule, std::string_view key,
                        std::string_view model_subject, const PatternSubjects& subjects,
                        bool subject_is_path, PermissionReason& reason) {
    std::string& why = reason.text;
    std::string& model_why = reason.model;
    why = rule_text(rule.source, key, rule.mode);
    model_why = model_rule_text(model_subject, rule.mode);
    reason.unallowed_stages.clear();
    if (rule.patterns.empty() ||
        (!subjects.whole && subjects.stages.empty() && subjects.restrict_only.empty())) {
        return rule.mode;
    }
    // Each subject gets ONE winner. Combination: any deny -> deny; any ask ->
    // ask; allow only when the allow path is open (the whole subject for
    // unstaged tools, every stage for staged ones). The whole command line
    // still counts for ask/deny -- rules like `* | sh` are
    // written against it -- but never vouches for allow.
    const bool fold_ask = rule.mode != PermissionMode::AlwaysDeny;
    std::optional<PermissionMode> restrictive;
    std::string restrictive_why;
    auto note = [&](PermissionMode mode, const std::string& glob) {
        if (!restrictive || mode < *restrictive) {
            restrictive = mode;
            restrictive_why = Quote(glob, mode);
        }
    };
    bool all_allowed = subjects.allow_eligible;
    std::string allow_why;
    // The subjects no allow pattern won: what a fall to the rule's mode
    // names, so a denied or asked call says which part kept it there.
    std::vector<std::string> unmatched;
    // Those an ask or deny won as well: every subject that was not allowed.
    std::vector<std::string> unallowed;
    auto judge = [&](const std::string& subject, bool can_allow) {
        const PermissionPatternRule* winner = Winner(rule.patterns, subject, subject_is_path,
                                                     fold_ask, can_allow && subjects.allow_eligible);
        if (can_allow && (winner == nullptr || winner->mode != PermissionMode::AlwaysAllow)) {
            unallowed.push_back(subject);
        }
        if (winner == nullptr) {
            if (can_allow) {
                all_allowed = false;
                unmatched.push_back(subject);
            }
            return;
        }
        if (winner->mode == PermissionMode::AlwaysAllow) {
            if (can_allow) allow_why = Quote(winner->glob, winner->mode);
            return;
        }
        note(winner->mode, winner->glob);
        if (can_allow) all_allowed = false;
    };
    if (subjects.stages.empty()) {
        if (subjects.whole) {
            judge(*subjects.whole, /*can_allow=*/true);
        } else {
            all_allowed = false;
        }
    } else {
        for (const auto& stage : subjects.stages) judge(stage, /*can_allow=*/true);
        // The whole line is judged even for ONE stage: a stage may drop part
        // of what was written (bash: a leading reserved word, `time make`
        // stages as `make`), so `deny: ["time *"]` can only ever match the
        // line. A line that is one of its stages was judged as that stage,
        // where an allow may vouch for it.
        if (subjects.whole && std::find(subjects.stages.begin(), subjects.stages.end(),
                                        *subjects.whole) == subjects.stages.end()) {
            judge(*subjects.whole, false);
        }
        if (subjects.stages.size() > 1) allow_why = "every command matches an allow pattern";
    }
    // Restrictive-only spellings: ask/deny rules match them, allow rules
    // never do (they could only widen through them).
    for (const auto& spelling : subjects.restrict_only) {
        if (const auto* winner =
                Winner(rule.patterns, spelling, subject_is_path, fold_ask, /*allow_competes=*/false);
            winner != nullptr) {
            note(winner->mode, winner->glob);
        }
    }
    // Named only when the call is not allowed: they are what kept it so.
    const auto name_unallowed = [&](PermissionMode mode) {
        if (!subjects.stages.empty() && mode != PermissionMode::AlwaysAllow) {
            reason.unallowed_stages = std::move(unallowed);
        }
        return mode;
    };
    if (restrictive) {
        why = restrictive_why;
        model_why = restrictive_why;
        return name_unallowed(*restrictive);
    }
    if (all_allowed && !allow_why.empty()) {
        why = allow_why;
        model_why = allow_why;
        return PermissionMode::AlwaysAllow;
    }
    // Fell to the rule's mode past allow patterns that might have let it
    // through: say why they did not, or the model is left reverse-engineering
    // the rule from a bare "bash=deny".
    const bool has_allow =
        std::any_of(rule.patterns.begin(), rule.patterns.end(),
                    [](const auto& p) { return p.mode == PermissionMode::AlwaysAllow; });
    if (has_allow && rule.mode != PermissionMode::AlwaysAllow) {
        std::string past;
        if (!subjects.allow_eligible) {
            past = "; allow patterns cannot vouch for this input (a shell command that writes "
                   "a file with `>` or reads one with `<`, or that cannot be read in full)";
        } else if (!unmatched.empty()) {
            past = "; no allow pattern matches ";
            for (std::size_t i = 0; i < unmatched.size(); ++i) {
                past += (i == 0 ? "`" : ", `") + unmatched[i] + "`";
            }
        }
        why += past;
        model_why += past;
    }
    return name_unallowed(rule.mode);
}

const ToolRule* RuleFor(const PermissionPolicy& policy, std::string_view key) {
    const auto it = policy.tools.find(std::string(key));
    return it == policy.tools.end() ? nullptr : &it->second;
}

// Folds the operator-only answer of an untrusted preset's policy over `mode`.
// The model's words drop the "project preset" framing: the rule that decided
// is what it can act on.
template <typename Resolve>
PermissionMode FoldOperatorOnly(const PermissionPolicy& policy, PermissionMode mode,
                                PermissionReason& why, Resolve&& resolve) {
    if (!policy.operator_only) return mode;
    PermissionReason floor_why;
    const PermissionMode floor = resolve(*policy.operator_only, floor_why);
    if (floor < mode) {
        why.text = "project preset may only narrow: " + floor_why.text;
        why.model = std::move(floor_why.model);
        why.unallowed_stages = std::move(floor_why.unallowed_stages);
        return floor;
    }
    return mode;
}

std::string Ticked(std::string_view key) { return "`" + std::string(key) + "`"; }

}  // namespace

PermissionMode PermissionPolicy::mode_for(std::string_view key, const PatternSubjects& subjects,
                                          bool subject_is_path, PermissionReason* reason) const {
    PermissionReason why;
    PermissionMode mode = PermissionMode::Ask;
    if (const ToolRule* rule = RuleFor(*this, key)) {
        mode = Evaluate(rule->call, key, Ticked(key), subjects, subject_is_path, why);
    } else {
        why = {"no permission rule for " + std::string(key), "no rule covers " + Ticked(key)};
    }
    mode = FoldOperatorOnly(*this, mode, why,
                            [&](const PermissionPolicy& floor, PermissionReason& floor_why) {
                                return floor.mode_for(key, subjects, subject_is_path, &floor_why);
                            });
    if (reason != nullptr) *reason = std::move(why);
    return mode;
}

PermissionMode PermissionPolicy::outside_mode_for(
    std::string_view key, const std::optional<std::filesystem::path>& absolute,
    PermissionReason* reason, bool in_read_root) const {
    PermissionReason why;
    PermissionMode mode = PermissionMode::Ask;
    const ToolRule* rule = RuleFor(*this, key);
    if (rule != nullptr && rule->outside) {
        PatternSubjects subjects;
        if (absolute) subjects.whole = absolute->string();
        // Under a read root only the rule's patterns speak: an operator's
        // deny or ask there still wins, its default mode does not apply.
        ModeRule lifted;
        const bool lift = in_read_root && absolute.has_value();
        if (lift) {
            lifted = *rule->outside;
            lifted.mode = PermissionMode::AlwaysAllow;
            lifted.source = "a read root";
        }
        mode = Evaluate(lift ? lifted : *rule->outside, std::string(key) + " outside the project",
                        Ticked(key) + " outside the project", subjects,
                        /*subject_is_path=*/true, why);
        // A path that did not resolve could be any path, so any deny or ask
        // pattern of the rule may cover it: it is never freer than the
        // strictest of them. Judged by the mode alone, `default: allow` with
        // `deny: [...]` let `> $OUT` through to wherever $OUT points.
        if (!absolute) {
            for (const auto& pattern : rule->outside->patterns) {
                if (pattern.mode == PermissionMode::AlwaysAllow || pattern.mode >= mode) continue;
                mode = pattern.mode;
                why.text = "the path is unknown, and " + Quote(pattern.glob, pattern.mode) +
                           " may cover it";
                why.model = why.text;
            }
        }
    } else {
        why = {"no outside-the-project rule for " + std::string(key),
               "no rule covers " + Ticked(key) + " outside the project"};
    }
    mode = FoldOperatorOnly(*this, mode, why,
                            [&](const PermissionPolicy& floor, PermissionReason& floor_why) {
                                return floor.outside_mode_for(key, absolute, &floor_why,
                                                              in_read_root);
                            });
    if (reason != nullptr) *reason = std::move(why);
    return mode;
}

bool PermissionPolicy::reads_only(std::string_view key) const {
    const ToolRule* rule = RuleFor(*this, key);
    return rule != nullptr && rule->reads_only;
}

std::vector<std::string> PermissionPolicy::ask_patterns_matching(
    std::string_view key, const PatternSubjects& subjects, bool subject_is_path) const {
    std::vector<std::string> out;
    if (operator_only) out = operator_only->ask_patterns_matching(key, subjects, subject_is_path);
    const ToolRule* rule = RuleFor(*this, key);
    if (rule == nullptr) return out;
    auto matches = [&](const std::string& subject) {
        for (const auto& pattern : rule->call.patterns) {
            if (pattern.mode == PermissionMode::Ask &&
                RuleMatches(pattern, subject, subject_is_path,
                            rule->call.mode != PermissionMode::AlwaysDeny)) {
                out.push_back(pattern.glob);
            }
        }
    };
    if (subjects.whole) matches(*subjects.whole);
    for (const auto& stage : subjects.stages) matches(stage);
    for (const auto& spelling : subjects.restrict_only) matches(spelling);
    return out;
}

std::vector<std::string> PermissionPolicy::outside_ask_patterns_matching(
    std::string_view key, const std::optional<std::filesystem::path>& absolute,
    bool in_read_root) const {
    std::vector<std::string> out;
    if (operator_only) {
        out = operator_only->outside_ask_patterns_matching(key, absolute, in_read_root);
    }
    const ToolRule* rule = RuleFor(*this, key);
    if (rule == nullptr || !rule->outside) return out;
    // Folded as outside_mode_for folds them: under a read root the rule's
    // mode is lifted to allow, so a case-folded ask match counts there too
    // -- judged by the written deny mode, the Ask mode_for found had no
    // pattern behind it here, and a session grant satisfied it unasked.
    const bool fold_ask = (in_read_root && absolute.has_value()) ||
                          rule->outside->mode != PermissionMode::AlwaysDeny;
    for (const auto& pattern : rule->outside->patterns) {
        if (pattern.mode != PermissionMode::Ask) continue;
        // An unresolved path may be the one the pattern names
        // (outside_mode_for judges it so).
        if (!absolute ||
            RuleMatches(pattern, absolute->string(), /*slash_terminates=*/true, fold_ask)) {
            out.push_back(pattern.glob);
        }
    }
    return out;
}

bool PermissionPolicy::ask_pattern_matches(std::string_view key, const PatternSubjects& subjects,
                                           bool subject_is_path) const {
    return !ask_patterns_matching(key, subjects, subject_is_path).empty();
}

bool PermissionPolicy::outside_ask_pattern_matches(
    std::string_view key, const std::optional<std::filesystem::path>& absolute,
    bool in_read_root) const {
    return !outside_ask_patterns_matching(key, absolute, in_read_root).empty();
}

bool PermissionPolicy::has_patterns(std::string_view key) const {
    if (operator_only && operator_only->has_patterns(key)) return true;
    const ToolRule* rule = RuleFor(*this, key);
    return rule != nullptr &&
           (!rule->call.patterns.empty() || (rule->outside && !rule->outside->patterns.empty()));
}

}  // namespace minimal::tools
