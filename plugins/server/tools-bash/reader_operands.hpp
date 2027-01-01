#pragma once

// The programs whose words say which files they read -- cat, grep, head,
// tail, wc, ls, find, sort, uniq, cut -- parsed only far enough to tell their
// path operands from their options, patterns and counts, and to spot the few
// forms that make them write a file (`sort -o f`, `uniq in out`, find's
// -delete and -fprint). The scanner hands the operands to `bash_read`, the
// path rule that judges them as the read tool judges a path.
//
// Deliberately small: a flat table per program of the options that take a
// value, the short ones GNU and BSD agree on and the common long ones. An
// option it does not know is a flag; a long option is matched whole, never
// as an abbreviation. Misreading a value as an operand judges a word as a
// path (stricter); an unusual option that reads, writes or runs something
// (`--files0-from`, `--compress-program`) is not seen -- a known limit
// (README, "Known limits"); on a pipe, a long option is enough to make the
// reader no pure filter.

#include <string>
#include <string_view>
#include <vector>

namespace minimal::tools_bash {

// One word of the call, as the scanner read it.
struct ReaderArg {
    enum class Kind {
        kLiteral,   // its text is exactly the word the program gets
        kGlob,      // an unquoted word with `*`, `?` or `[`: the shell expands it
        kOneWord,   // computed, but one word (`"$F"`, `~/x`): a path nobody can name here
        kComputed,  // an unquoted expansion or substitution: any number of words
    };
    std::string text;  // quotes removed (kLiteral, kGlob); as written otherwise
    Kind kind = Kind::kLiteral;
};

// What one call of a known reader does with its words.
struct ReaderCall {
    // The files it reads: its path operands and path-valued options, in
    // order. A reader given no operand that reads its working directory
    // (`ls`, `find`, `grep -r`) reads ".".
    std::vector<ReaderArg> reads;
    // It recurses into the directories it is given (`grep -r`, `-R`,
    // `--recursive`, `-d recurse`). The directories are its reads, judged
    // by their own path: what lies under them is not enumerated.
    bool recursive = false;
    // It reads standard input: no file operand (`grep x`, `head -n 5`).
    bool reads_stdin = false;
    // Its words are not all understood (an unquoted expansion, which may be
    // any number of words): what else it reads is unknown.
    bool reads_unknown = false;
    // Files a flag or operand makes it WRITE (`sort -o f`, `uniq in out`,
    // `find -fprint f`, `sort -T d`; find's -delete writes under its start
    // paths).
    std::vector<ReaderArg> writes;
    // A reader that can write (sort, uniq, find) was given a word this scan
    // cannot read (an unquoted expansion, an option's value included): it
    // may be a write option, an output operand or a find action, so the call
    // may write somewhere unknown.
    bool writes_unknown = false;
    // It is given a long option (`--x`). The rare options that read a file
    // list, run a program or take a file of their own are all long ones
    // (`--files0-from`, `--compress-program`, `--random-source`), and the
    // table names none of them: such a call is no pure filter.
    bool long_option = false;
};

// Whether `program` (a basename) is one of the known readers.
bool IsKnownReader(std::string_view program);

// Whether `program` is one that, reading only its standard input, is a pure
// filter on a pipe (grep, head, tail, wc, sort, uniq, cut).
bool IsPipeFilterProgram(std::string_view program);

// `args`: the words after the program name. Only for IsKnownReader programs.
ReaderCall AnalyzeReader(std::string_view program, const std::vector<ReaderArg>& args);

// A filter, given its analysis: it reads nothing but standard input, writes
// nothing, and is spelled with short options only.
bool IsPureFilter(const ReaderCall& call);

}  // namespace minimal::tools_bash
