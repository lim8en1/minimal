#pragma once

// The permissions of tools-bash's tools: their defaults, and the keys an
// operator (plugins.d/tools-bash.json "permissions") or a preset (`plugins:
// - tools-bash: {...}`) may set over them. The standard slice shape --
// minimal/tools/permission_spec.hpp.

#include "minimal/tools/permission_spec.hpp"

namespace minimal::tools_bash {

// The rule bash's output redirects are judged by: not a tool, a path rule.
inline constexpr std::string_view kRedirectRule = "bash_redirect";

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
// target the shell computes (`> ~/x`, `> $OUT`, one after a `cd`, any in a
// command the scan could not fully read) is judged as outside, with no path
// to match.
//
// bash's brief note tells the model how the gate reads a command line --
// the scanner's stages, env prefixes, redirects and what it cannot read --
// since a bare `git diff *` line does not say that `VAR=x git diff` or
// `git diff > f` falls outside it. In the model's words: no config key.
inline tools::BriefNote ShellBriefNote() {
    return {.allow_only =
                "A shell command is allowed only when every command in it matches an allowed "
                "pattern: each part of a pipeline or of a `&&`, `||` or `;` list, and each "
                "`$(...)` or backtick substitution (backticks inside double quotes included). A "
                "variable set in front of a command (`VAR=x cmd`) is part of that command, so "
                "`VAR=x git diff` does not match `git diff *`, and `export VAR=x` is a command "
                "of its own. A redirect into a file (`>`, `>>`, `&>`) is a write: its target "
                "path must also be allowed by the shell's redirect rule above. A target the "
                "shell computes (`> $OUT`, `> ~/x`), a redirect after a `cd` in the same "
                "command, a redirect from a file (`< f`), and a command that cannot be read in "
                "full (`eval`, a command held in a variable) are denied.",
            .denied = "Shell rules are checked against each command in a pipeline or a `&&`, "
                      "`||` or `;` list and each `$(...)` or backtick substitution: a denied "
                      "pattern on any part denies the whole command, and an exception holds "
                      "only when every part matches it."};
}

inline tools::PermissionSpec MakePermissionSpec() {
    using tools::PatternSubjectKind;
    using tools::PermissionMode;
    return {.tools = {{"bash", PermissionMode::Ask, PatternSubjectKind::kCommand,
                       /*path_confined=*/false, /*deny=*/{}, /*mode_of=*/{}, ShellBriefNote()},
                      {std::string(kRedirectRule), PermissionMode::Ask, PatternSubjectKind::kPath,
                       true, {"**/.env", "**/.env.*"}, "bash"}},
            .out_of_workdir = PermissionMode::Ask};
}

}  // namespace minimal::tools_bash
