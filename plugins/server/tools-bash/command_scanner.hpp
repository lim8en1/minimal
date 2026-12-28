#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace minimal::tools_bash {

// Best-effort extraction of the command words a shell string will invoke, for
// the permission prompt's disclosure.
//
// This is NOT a security control and never rejects anything -- the string is
// handed to /bin/sh verbatim regardless of what happens here. Its only job is to
// answer "which programs can I name, so the operator can grant them for the
// session". Its failure mode is therefore "offer fewer grants", never "block the
// user's work". That inversion is deliberate: the predecessor of this file was a
// tokenizer that rejected shell metacharacters, which cost pipes and bought no
// safety (see ARCHITECTURE.md -- Bash).
//
// Parsing is `tree-sitter-bash` (vendored via FetchContent, see CMakeLists.txt):
// the grammar yields a `command_name` node at every command position -- inside
// if/while/for, function bodies, subshells, command substitutions -- which is
// the whole class the hand-rolled walker this replaced could only approximate.
//
// `complete` is false only when the PROGRAM ITSELF is not a literal in the
// string -- `$X args`, `eval "$CMD"`, `. script`. There is then nothing to
// name, and a grant for something unnamed would be meaningless. It is
// emphatically not a list of scary constructs: `$(...)` and backticks are a
// nested command context, not a blind spot, so `make -j$(nproc)` is complete
// and yields {make, nproc}. Treating substitution as blindness would strand a
// large slice of everyday commands in permanent re-prompting.
//
// THE POSTURE THAT MAKES A GRAMMAR SAFE HERE: tree-sitter is error-recovering
// -- it produces a tree for input it does not understand rather than refusing
// -- so the walker treats every ERROR and MISSING node in the parse as "I did
// not understand this" and sets complete = false. A hand-rolled walker cannot
// distinguish "I parsed this" from "I mis-parsed this", which is exactly how
// the reserved-word hole (below) once produced complete = true on a string it
// had misread. The error signal is the point of the grammar, not a bonus.
//
// THE INVARIANT THIS OWES ITS CALLER: a program that appears as a LITERAL in a
// command position is either named in `command_words` or `complete` is false.
// Never both missing. `complete` is what lets ToolExecutor satisfy the grant
// conjunction without a prompt, so a string this claims to have understood
// fully, while having silently dropped one of its programs, authorises more
// than the operator ever saw. Shell reserved words broke exactly this once:
// `then` and `if` were recorded AS programs, which consumed the command slot
// and demoted the real program to an argument, so `ls; if true; then rm -rf /;
// fi` disclosed only {ls} and reported itself complete.
//
// Known and accepted limit: this can only see SYNTACTIC invocations. Semantic
// indirection is invisible to any parser -- `find . | xargs rm` yields
// {find, xargs} and never names rm; `make` runs whatever the Makefile says. The
// disclosure is a lower bound and the prompt must say so. That is a DIFFERENT
// thing from the bug above, and the difference is what the operator was shown:
// granting xargs is a decision about xargs, taken knowingly. Nobody decides
// anything about a program that was never disclosed.
struct ScanResult {
    std::vector<std::string> command_words;  // in first-appearance order, deduplicated
    // One entry per `command` node the tree contains (top level and nested:
    // subshells, substitutions, do-groups), in tree order -- the text of the
    // whole simple command without its redirects, `time`/`coproc` in the
    // command slot demoted to what follows them -- plus one per statement
    // that sets shell variables (below), as written. This is what per-stage
    // pattern matching runs over: "git *" should match the stage `git status`
    // of `git status | wc -l`, not the whole line.
    //
    // Redirects are not part of a stage (`> /dev/null rm -rf /` stages as
    // `rm -rf /`, `sh <<< "$s"` as `sh`): a rule names a program and its
    // words, and wherever a redirect sits it is judged on its own -- a write
    // by `bash_redirect`, an input as nothing at all.
    //
    // An env prefix IS part of the stage (`GIT_EXTERNAL_DIFF=x git diff`):
    // it changes what the program does -- that one makes git run x -- so an
    // allow written for `git diff *` must not vouch for it. Allowing such a
    // stage takes a pattern that spells the assignment. The statements that
    // change the shell's own variables -- `export X=y`, `X=y`, `unset X` --
    // are stages too, so the allow conjunction has to cover them as well;
    // the arithmetic counter of `for ((i=0; ...))` is not one.
    std::vector<std::string> stages;
    // The stages that had an env prefix, without it (`FOO=1 sudo x` ->
    // `sudo x`): for ask/deny matching ONLY, so a deny anchored at the
    // program word still catches the prefixed spelling.
    std::vector<std::string> unprefixed_stages;
    // Whether an `allow` pattern rule may act on `stages`. This is the PERMIT
    // direction of the old reject-the-metacharacters scanner: it does not gate
    // execution, only whether a config allow can skip the prompt, so failure
    // is always the safe direction (the Ask default stands). Ineligible when
    // the parse was not complete, no stages were found, or ANY stage writes to
    // a file -- an output redirect is a write the pattern layer has no rules
    // for (`git diff > /tmp/x` is not what "allow git diff" said), or
    // brace-expands a word (expands_braces); a read does not -- its files are
    // judged on their own (read_targets). An inert redirect stays
    // eligible: fd dups (`2>&1`, `2>&-`) carry no path, and `/dev/null` is
    // not a file anyone wants a rule about.
    bool allow_eligible = true;

    bool complete = true;

    // Output redirects that write a file (`> f`, `>> f`, `&> f`; not
    // /dev/null or an fd duplication), for the redirect rule (bash_redirect):
    // a write the pattern layer can judge by its PATH once the target is
    // known. `write_targets` holds each literal target as written (quotes
    // removed, relative to the shell's cwd); `write_targets_known` is false
    // when any target is computed or expanded (`> $OUT`, `> ~/x`, `> *.log`),
    // the command changes directory to one this scan cannot name (`cd $D &&
    // x > f`) or the parse is not complete (a program it could not name may
    // be a cd), since then no target can be resolved from here; after a
    // literal cd (`cd d && x > f`) the targets stay known, and the tool
    // judges them in each directory the shell may be in. A redirect this scan cannot read
    // (`1<>f`, which the grammar does not know) is a write with an unknown
    // target.
    bool writes_files = false;
    std::vector<std::string> write_targets;
    bool write_targets_known = true;
    // The command may change directory before a redirect opens its target
    // or a reader its file (a `cd`/`pushd`/`popd`, or a parse not complete
    // enough to rule one out): relative targets are then judged in every
    // directory cd_targets can lead to, or -- when those are not known --
    // as unknown.
    bool cwd_moves = false;

    // The files the call reads that no stage's pattern can vouch for: an
    // input redirect's target (`head < f`; not `/dev/null` or `<&N`), and the
    // path operands of the programs this scan knows only read
    // (reader_operands.hpp: `cat f`, `grep x f`, `ls d`; "." for one that
    // reads its working directory), for the read rule (bash_read) to judge
    // as the read tool judges a path. Each as written, relative to the
    // shell's cwd. `read_targets_known` is false when one is computed or
    // not understood (`cat $F`, `head < $F`, `cat ../*`, a reader word that
    // is an unquoted expansion).
    std::vector<std::string> read_targets;
    bool read_targets_known = true;
    // Each recursive grep, however it asks to recurse (`-r`, `-R`, `-nr`,
    // `--recursive`, `-d recurse`, a flag after the pattern, behind a
    // wrapper), spelled `grep -r <its operands>`: one form an ask or deny
    // pattern can name (`"grep -r*"`), for those rules only. Its directories
    // are read_targets like any other operand, judged by their own path:
    // what lies under them is not enumerated -- a hard link, a symlink grep
    // follows and a file that appears after the check are out of any path
    // rule's reach.
    std::vector<std::string> recursive_grep_spellings;

    // Stages that are filters on a pipe: a known filter program (grep, head,
    // tail, wc, sort, uniq, cut) after the first stage of a pipeline, with no
    // env prefix, reading only its standard input -- no file operand, no
    // option that reads, writes or runs anything (`git log | grep fix |
    // head -n 5`). They read only what the stage before them wrote, so an
    // allow need not cover them; ask/deny rules still see them.
    std::vector<std::string> filter_stages;

    // The directories `cd`/`pushd` move to, in order, as written; false when
    // one cannot be named (`cd`, `cd -`, `cd $D`, a `popd`). With cwd_moves,
    // a relative read is judged in each directory the shell may be in.
    std::vector<std::string> cd_targets;
    bool cd_targets_known = true;

    // An unquoted word the shell brace-expands (`{a,b}`, `x{,.bak}`,
    // `{1..3}`): the program receives other words than the line spells, so
    // an allow written for the text cannot vouch for it. Keeps allow rules
    // inert.
    bool expands_braces = false;

    // The command line as the whole-line pattern subject: trimmed, and --
    // when the parse is complete -- without its inert redirects (`2>
    // /dev/null`, `2>&1`, `>&-`, `< /dev/null`), which touch no file. A rule
    // names a program and its words; left in, `2> /dev/null` read as a path
    // argument to a `git diff* /*` deny. An incomplete parse keeps every
    // character.
    std::string line;
};

ScanResult ScanCommand(std::string_view command);

}  // namespace minimal::tools_bash
