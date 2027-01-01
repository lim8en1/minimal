#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "minimal/tools/permission_types.hpp"

namespace minimal::tools {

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
    // The tool only reads the path it names (ToolPermissionSpec::reads_only):
    // a read root outside the project lifts `outside`'s default mode for it.
    bool reads_only = false;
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
    // A staged subject's (bash's) stages no allow pattern won, as matched:
    // the part of the call that kept it from being allowed. Empty when the
    // call is allowed (by a pattern or the rule's default), for an unstaged
    // subject, and for a rule with no patterns to win one.
    std::vector<std::string> unallowed_stages{};
};

// One step of the gate that resolved a call to ask (ToolExecutor::Explain
// keeps every one, not only the last): what an advisor reads to know WHY it
// is asked, as structure rather than the operator's text. Facts only -- no
// config file, preset or key name -- so a consumer may show them to a model.
struct AskCause {
    enum class Kind {
        Rule,          // the tool's own rule: its mode, an ask pattern, or no rule at all
        OutsideRead,   // the call's path is outside the project; the tool only reads it
        OutsideWrite,  // the call's path is outside the project; the tool may write it
        FileRead,      // a file the call reads beyond its path (bash: `cat f`, `< f`)
        FileWrite,     // a file the call writes beyond its path (bash: `> f`, `sort -o f`)
        Model,         // the plugin permission model governing the tool
        Tool,          // the tool's own narrowing of this input
    };
    Kind kind = Kind::Rule;
    // Outside*, File*: the file, absolute, when the host placed it. Nullopt
    // when it could not: a path the shell computes (`> $OUT`, `> ~/x`), or
    // one that does not resolve.
    std::optional<std::filesystem::path> path{};
    // Rule: PermissionReason::unallowed_stages.
    std::vector<std::string> unallowed_stages{};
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
    // No winner -> the rule's mode. On a path, a deny pattern -- and an ask
    // pattern, unless the rule's mode is deny -- also matches with ASCII case
    // folded (a case-insensitive filesystem opens `.env` for `.ENV`); an
    // allow matches as written. `reason` receives the rule that decided, in
    // both registers (PermissionReason).
    PermissionMode mode_for(std::string_view key, const PatternSubjects& subjects,
                            bool subject_is_path, PermissionReason* reason = nullptr) const;

    // The outside-the-project fold for a path-bearing tool: the tool's
    // `outside` rule against `absolute` (nullopt = the path did not resolve:
    // the rule's mode, tightened by any ask or deny pattern of the rule,
    // since the path could be one of theirs). Ask when the tool has no such
    // rule. `in_read_root`: `absolute` lies under a read root and the tool
    // only reads -- the rule's patterns still decide, but where none
    // matches the answer is allow, not the rule's mode (the caller decides
    // that; this only applies it).
    PermissionMode outside_mode_for(std::string_view key,
                                    const std::optional<std::filesystem::path>& absolute,
                                    PermissionReason* reason = nullptr,
                                    bool in_read_root = false) const;

    // Whether the rule for `key` only reads its path (ToolRule::reads_only).
    bool reads_only(std::string_view key) const;

    // True when an `ask` pattern rule for this tool matches the whole
    // subject or any stage (on a path, case-folded as mode_for matches it). An operator-written ask is a demand to be asked
    // about THAT invocation, so the executor never lets a session grant
    // satisfy it: a blanket grant on /usr/bin/git (minted from a `git status`
    // prompt) must not carry `git push --force` past `ask: ["git push *"]`.
    bool ask_pattern_matches(std::string_view key, const PatternSubjects& subjects,
                             bool subject_is_path) const;

    // ask_pattern_matches for the tool's `outside` rule: an `ask` pattern
    // there matches `absolute` (nullopt = unresolved, which any ask pattern
    // may cover). The same demand to be asked about that path.
    // `in_read_root` as outside_mode_for takes it: the two must match the
    // same patterns.
    bool outside_ask_pattern_matches(std::string_view key,
                                     const std::optional<std::filesystem::path>& absolute,
                                     bool in_read_root = false) const;

    // The `ask` globs behind ask_pattern_matches / outside_ask_pattern_matches,
    // as written (operator_only's first): what a tree walk compares to tell
    // whether the ask its root was approved under is the one a file falls to.
    std::vector<std::string> ask_patterns_matching(std::string_view key,
                                                   const PatternSubjects& subjects,
                                                   bool subject_is_path) const;
    std::vector<std::string> outside_ask_patterns_matching(
        std::string_view key, const std::optional<std::filesystem::path>& absolute,
        bool in_read_root = false) const;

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
