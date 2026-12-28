#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace minimal::tools {

// --- Consent scoping ---------------------------------------------------------
//
// A tool may disclose what an invocation will actually reach, so an `Ask` prompt
// can offer session-scoped grants ("allow /usr/bin/make * this session") instead
// of asking about every invocation. This is a prompt-fatigue mechanism, NOT a
// security boundary: a grant is blanket permission for that key, and for bash a
// disclosure is a lower bound (`find . | xargs rm` names find and xargs, never
// rm). Nothing here constrains what a tool can do -- the permission mode does.
struct GrantOffer {
    std::string key;    // stable, e.g. "bash:/usr/bin/make" -- what gets remembered
    std::string label;  // human-facing, e.g. "/usr/bin/make *"
};

struct PermissionDisclosure {
    std::string summary;             // one line for the prompt
    std::vector<GrantOffer> grants;  // what could be named; may be a lower bound
    // False when the invocation cannot be named at all (bash: `eval "$X"`, `$X
    // args`). Such a disclosure can never satisfy the grant conjunction -- see
    // ToolExecutor::SatisfiedByGrants for why that is a logic requirement rather
    // than a policy judgement about which programs are dangerous.
    bool complete = true;
    // What the call will change, shown before the operator answers (a
    // write's content, an edit's old and new text): lines prefixed "+ " and
    // "- ", or free text. Display only, never parsed; empty = nothing to show.
    std::string preview = {};
};

// Ordered: Deny < Ask < Allow. The ordering is the point -- most_restrictive() is
// the lattice meet, and several composition rules depend on it.
enum class PermissionMode { AlwaysDeny = 0, Ask = 1, AlwaysAllow = 2 };

// Config spellings: "allow" | "ask" | "deny". One table per enum
// (permission.cpp) serves both directions; the *_from_name lookups return
// nullopt for an unknown spelling, and callers turn that into their
// user-facing error.
std::string_view mode_name(PermissionMode mode);
std::optional<PermissionMode> mode_from_name(std::string_view name);
// Every spelling, in table order -- a config form's choices.
std::vector<std::string_view> mode_names();

// allow+ask = ask, ask+deny = deny, deny+allow = deny.
constexpr PermissionMode most_restrictive(PermissionMode a, PermissionMode b) {
    return (static_cast<int>(a) < static_cast<int>(b)) ? a : b;
}

// Least to most permissive.
enum class PermissionRunMode { AllowOnly, Normal, Bypass };

// Bypass    -> base's Allow/Deny pass through; base's Ask becomes Allow. Bypass
//              answers prompts on the operator's behalf; it never overrides a
//              configured or preset Deny (a plan agent's write deny, a dotenv
//              pattern, a parent ceiling all still hold).
// AllowOnly -> base's Allow/Deny pass through; base's Ask becomes Deny, so a
//              non-interactive run auto-denies instead of blocking forever on a
//              human who was never attached.
// Normal    -> base unchanged.
constexpr PermissionMode apply_run_mode(PermissionMode base, PermissionRunMode run_mode) {
    switch (run_mode) {
        case PermissionRunMode::Bypass:
            return base == PermissionMode::Ask ? PermissionMode::AlwaysAllow : base;
        case PermissionRunMode::AllowOnly:
            return base == PermissionMode::Ask ? PermissionMode::AlwaysDeny : base;
        case PermissionRunMode::Normal:
            break;
    }
    return base;
}

// A child session may never be more permissive than its parent.
constexpr PermissionRunMode clamp_run_mode(PermissionRunMode parent, PermissionRunMode child) {
    return (static_cast<int>(child) < static_cast<int>(parent)) ? child : parent;
}

// "normal" | "bypass" | "allow-only".
std::string_view run_mode_name(PermissionRunMode mode);
std::optional<PermissionRunMode> run_mode_from_name(std::string_view name);
std::vector<std::string_view> run_mode_names();

// One glob pattern rule on one subject. The glob grammar and the two subject
// flavors (paths vs command lines) live in pattern_match.hpp.
struct PermissionPatternRule {
    std::string glob;
    PermissionMode mode = PermissionMode::Ask;
};

// The subject set an invocation presents to pattern rules: the tool's
// whole-line subject (`bash: git status | wc -l`) plus, when the tool can
// decompose it, its per-stage subjects (`git status`, `wc -l`). Default-
// constructible: the "no stages" state is what path tools and stage-free
// tests want.
struct PatternSubjects {
    std::optional<std::string> whole;
    std::vector<std::string> stages;  // empty = no staged matching
    // false = allow-mode pattern rules must not act on this invocation (the
    // tool could not vouch for the decomposition). ask/deny rules still match.
    bool allow_eligible = true;
    // Extra spellings matched by ask/deny rules only (Tool::
    // PatternRestrictSubjects) -- never by the allow conjunction.
    std::vector<std::string> restrict_only;
};

// A mode plus the pattern rules that refine it. A matching rule replaces the
// mode; among matching rules a deny wins outright, otherwise the most
// SPECIFIC rule wins (most literal characters; ties go to the stricter), so
// `default: deny` + `allow: ["git status"]` carves out exactly that command.
struct ModeRule {
    PermissionMode mode = PermissionMode::Ask;
    std::vector<PermissionPatternRule> patterns;
    // Where `mode` came from, for explanations: "tools-fs default",
    // "plugins.d/tools-bash.json", "preset".
    std::string source;
};

// A plugin's own words for the model's permissions brief, said once after
// all of the brief's lines wherever a rule carrying them is listed: how the plugin
// reads the subject its patterns match, which the rule lines alone cannot
// say. Written in the names the model calls -- never a config file, key or
// path. Core carries them from the spec (ToolPermissionSpec::brief_note) and
// never writes or reads them. Empty: nothing is said.
struct BriefNote {
    std::string allow_only;  // where the whole rule is listed (an allow-only session)
    std::string denied;      // where only what no prompt can approve is, and this rule denies some
};

// One tool's resolved permission rule: its own mode and patterns, and -- for
// a path-bearing tool -- the rule for paths that resolve outside the project.
struct ToolRule {
    ModeRule call;
    // Set for tools whose plugin declared them path-confined. Its patterns
    // match the canonical ABSOLUTE path. Folded most-restrictively over
    // `call` when an invocation's path is outside the project root.
    std::optional<ModeRule> outside;
    // The subject is a command line matched stage by stage: what the
    // permissions brief calls this rule's subjects ("commands").
    bool staged = false;
    BriefNote brief_note;
};

// The rule behind a permission answer, in both registers, kept in one value
// so the two can never be swapped: `text` is the operator's and may say
// where the rule is written (the prompt, the log, /permissions); `model` is
// what a denial shows the model and names no config file, preset or key
// (model_rule_text; docs/PLUGINS.md "What a tool tells the model").
struct PermissionReason {
    std::string text;
    std::string model;
};

// What ToolExecutor consults for every tool no plugin permission MODEL
// claims: the per-tool rules the plugins' permission specs produced for one
// preset (tools::PermissionSpec, permission_spec.hpp). A tool absent from the
// map has no rule -- it asks.
struct PermissionPolicy {
    std::unordered_map<std::string, ToolRule> tools;  // by PERMISSION key
    // Set for a project-local (untrusted) preset: the same rules WITHOUT the
    // preset's own slices. Every answer folds with it most-restrictively, so
    // such a preset may only narrow what the operator allowed.
    std::shared_ptr<const PermissionPolicy> operator_only;

    // The call's mode. `subjects` is what the tool's pattern rules match --
    // a canonical path for confinement tools (`subject_is_path`), the
    // command line and its stages for bash. Matching, per subject set:
    //   Ask / Deny -- a winning ask/deny on the whole line OR any stage.
    //   Allow -- every stage (or the whole subject, unstaged) must be won by
    //     an allow rule, and the tool must vouch for the decomposition
    //     (allow_eligible).
    // No winner -> the rule's mode. `reason` receives the rule that decided,
    // in both registers (PermissionReason).
    PermissionMode mode_for(std::string_view key, const PatternSubjects& subjects,
                            bool subject_is_path, PermissionReason* reason = nullptr) const;

    // The outside-the-project fold for a path-bearing tool: the tool's
    // `outside` rule against `absolute` (nullopt = the path did not resolve:
    // the rule's mode, tightened by any ask or deny pattern of the rule,
    // since the path could be one of theirs). Ask when the tool has no such
    // rule.
    PermissionMode outside_mode_for(std::string_view key,
                                    const std::optional<std::filesystem::path>& absolute,
                                    PermissionReason* reason = nullptr) const;

    // True when an `ask` pattern rule for this tool matches the whole
    // subject or any stage. An operator-written ask is a demand to be asked
    // about THAT invocation, so the executor never lets a session grant
    // satisfy it: a blanket grant on /usr/bin/git (minted from a `git status`
    // prompt) must not carry `git push --force` past `ask: ["git push *"]`.
    bool ask_pattern_matches(std::string_view key, const PatternSubjects& subjects,
                             bool subject_is_path) const;

    // ask_pattern_matches for the tool's `outside` rule: an `ask` pattern
    // there matches `absolute` (nullopt = unresolved, which any ask pattern
    // may cover). The same demand to be asked about that path.
    bool outside_ask_pattern_matches(std::string_view key,
                                     const std::optional<std::filesystem::path>& absolute) const;

    // The `ask` globs behind ask_pattern_matches / outside_ask_pattern_matches,
    // as written (operator_only's first): what a tree walk compares to tell
    // whether the ask its root was approved under is the one a file falls to.
    std::vector<std::string> ask_patterns_matching(std::string_view key,
                                                   const PatternSubjects& subjects,
                                                   bool subject_is_path) const;
    std::vector<std::string> outside_ask_patterns_matching(
        std::string_view key, const std::optional<std::filesystem::path>& absolute) const;

    // True when the tool's call or outside rule carries pattern rules (here
    // or in operator_only) -- only then is a pattern subject worth computing,
    // or a per-file check of a walk.
    bool has_patterns(std::string_view key) const;
};

// "<where>: <key>=<mode>" -- the one shape every rule is named in, for
// explanations. Exposed so plugin permission models name their rules the
// same way core does.
std::string rule_text(std::string_view where, std::string_view key, PermissionMode mode);

// The same rule in the words a denial shows the MODEL: what it governs and
// what it says, never where it is written -- no config file, preset or key
// name (docs/PLUGINS.md "What a tool tells the model"). The model can act on
// "a rule denies `bash`" (try another way, or tell the user); it can do
// nothing with "plugins.d/tools-bash.json". `subject` is the model's words
// for what the rule governs ("`bash`", "the `github` toolset").
std::string model_rule_text(std::string_view subject, PermissionMode mode);

}  // namespace minimal::tools
