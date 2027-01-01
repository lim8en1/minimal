#pragma once

// The permissions of tools-bash's tools: their defaults, and the keys an
// operator (plugins.d/tools-bash.json "permissions") or a preset (`plugins:
// - tools-bash: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_bash {

// The rule bash's output redirects are judged by: not a tool, a path rule.
inline constexpr std::string_view kRedirectRule = "bash_redirect";
// The rule the files a command reads are judged by (an input redirect, a
// known reader's path operands): not a tool, a path rule.
inline constexpr std::string_view kReadRule = "bash_read";

// bash asks; pattern rules match the command line and each of its stages
// (`allow` needs every stage covered, a `deny` on any stage wins).
// bash_redirect judges each file a command writes through a redirect -- `>`,
// `>>`, `>|`, `&>`, `&>>`, any of them on another fd (`2>`), and `>&` to a
// name rather than an fd number: its patterns match the target's canonical
// absolute path, outside the project folds in `out_of_workdir`, and the
// dotenv files are denied as for the write tool. It refines bash (mode_of):
// a target in the project no pattern matches gets bash's mode -- the rule's
// default, not the answer a bash allow pattern gave the command -- so a
// config that never names it is unchanged there; outside the project it
// asks (or is denied, where bash is) even when bash itself is allowed. A
// target the shell computes (`> ~/x`, `> $OUT`, any in a command the scan
// could not fully read) is judged as outside, with no path to match. A
// relative target is judged where the command starts: a `cd` in it is not
// followed. The files a known reader's flags write (`sort -o f`, find's
// -delete) are judged here too.
//
// bash's brief note tells the model how the gate reads a command line --
// the scanner's stages, env prefixes, redirects and what it cannot read --
// since a bare `git diff *` line does not say that `VAR=x git diff` or
// `git diff > f` falls outside it. In the model's words: no config key.
inline tools::BriefNote ShellBriefNote() {
    return {.allow_only =
                "A shell command is allowed only when every command in it is: each part of a "
                "pipeline or of a `&&`, `||` or `;` list, and each "
                "`$(...)` or backtick substitution (backticks inside double quotes included). A "
                "variable set in front of a command (`VAR=x cmd`) is part of that command, so "
                "`VAR=x git diff` does not match `git diff *`, and `export VAR=x` is a command "
                "of its own. A redirect into a file (any `>` form) and a file `sort`, `uniq` or "
                "`find` writes (`sort -o f`, find's `-delete`) are writes: the path must also be "
                "allowed by the shell's redirect "
                "rule above. A filter on a "
                "pipe that reads and writes no file and takes only short options (`| grep x`, "
                "`| head -n 20`, `| wc -l`, `| sort -r`, `| uniq`, `| cut ...`) needs no "
                "pattern. A file given to `cat`, `grep`, "
                "`head`, `tail`, `wc`, `ls`, `find`, `sort`, `uniq` or `cut`, or read with "
                "`< f`, is a read: its path must also be allowed by the shell's read rule "
                "above (for `grep -r`, the directory it is given; `~/x` given to one is in "
                "the home directory). A write to a path the shell computes (`> $OUT`, `> ~/x`) is "
                "judged by the redirect rule as one outside the project; a read from one "
                "(`cat \"$F\"`) is refused only where reads outside the project are. A "
                "command that cannot be read in full (`eval`, a command held in a variable, a "
                "brace word like `{a,b}`) matches no allowed pattern.",
            .denied = "Shell rules are checked against each command in a pipeline or a `&&`, "
                      "`||` or `;` list and each `$(...)` or backtick substitution: a denied "
                      "pattern on any part denies the whole command, and an exception holds "
                      "only when every part matches it."};
}

// bash_read judges each file a command reads that no stage's pattern can
// vouch for: an input redirect's target (`< f`), and the path operands of
// the programs the scan knows only read -- cat, grep, head, tail, wc, ls,
// find, sort, uniq, cut (`grep x f`, `ls d`; their working directory when
// they read one with no operand). The paths the command names, not every
// file it may reach: `grep -r x src` is judged as a read of `src`, and a
// relative path where the command starts (a `cd` in it is not followed).
// A reader's operand `~/x` is under the session's home directory (an
// input redirect's `< ~/x` is not placed). Allowed in the project,
// the dotenv files denied; outside it `out_of_workdir`, ask by default --
// `cat ../other/x`, `ls ~`, `find / -name x` ask, and the read-only presets
// deny them. It only reads (reads_only): a read root a plugin contributes is
// not outside for it. Its own keys only: bash's plugin-level keys are
// command globs, never matched against a path -- but the plugin-level
// `out_of_workdir` applies to it as to bash_redirect. A path the shell
// computes (`cat "$F"`, `< $F`, `cat ../*`) cannot be placed: it is refused
// where `out_of_workdir` denies, and otherwise judged as in the project --
// asking about every computed path would stall everyday commands.
inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PatternSubjectKind;
    using tools::PermissionMode;
    const std::vector<std::string> dotenv{"**/.env", "**/.env.*"};
    return {.tools = {{.tool = "bash",
                       .mode = PermissionMode::Ask,
                       .patterns = PatternSubjectKind::kCommand,
                       .brief_note = ShellBriefNote()},
                      {.tool = std::string(kRedirectRule),
                       .mode = PermissionMode::Ask,
                       .patterns = PatternSubjectKind::kPath,
                       .path_confined = true,
                       .deny = dotenv,
                       .mode_of = "bash"},
                      {.tool = std::string(kReadRule),
                       .mode = PermissionMode::AlwaysAllow,
                       .patterns = PatternSubjectKind::kPath,
                       .path_confined = true,
                       .deny = dotenv,
                       .own_keys_only = true,
                       .reads_only = true}},
            .out_of_workdir = PermissionMode::Ask};
}

}  // namespace minimal::tools_bash
