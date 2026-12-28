#pragma once

// The programs whose words say which files they read -- cat, grep, head,
// tail, wc, ls, find, sort, uniq, cut -- parsed far enough to tell their
// path operands from their options, patterns and counts, and to spot the
// forms that make them write a file or run a program. The scanner hands the
// operands to `bash_read`, the path rule that judges them as the read tool
// judges a path: what a reader reads is a read, wherever the call sits.
//
// Only options GNU and BSD agree take a value are parsed as taking one;
// anything else is a flag. Misreading a value as an operand judges a word
// as a path (stricter); the reverse would skip a path, so it is avoided.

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
    // It reads every file under the directories it is given (`grep -r`):
    // what a directory holds is read, not only its name -- except what its
    // filters leave out (grep's --include, --exclude, --exclude-dir globs,
    // matched against a file's or directory's name).
    bool recursive = false;
    std::vector<std::string> include, exclude, exclude_dir;
    // It reads standard input: no file operand (`grep x`, `head -n 5`).
    bool reads_stdin = false;
    // Its words are not all understood (an unquoted expansion, an option
    // that reads a list of names from a file): what else it reads is
    // unknown, so its reads are judged as unknown too.
    bool reads_unknown = false;
    // Files a flag or operand makes it WRITE (`sort -o f`, `uniq in out`,
    // `find -fprint f`), and whether it also writes where no word says
    // (`find -delete`, `sort -T dir`).
    std::vector<ReaderArg> writes;
    bool writes_unknown = false;
    // Commands it runs (`find -exec rm {} ;`), each as its words, and
    // whether it runs one no word names (`sort --compress-program=$P`).
    std::vector<std::vector<ReaderArg>> runs;
    bool runs_unknown = false;
};

// Whether `program` (a basename) is one of the known readers.
bool IsKnownReader(std::string_view program);

// Whether `program` is one that, reading only its standard input, is a pure
// filter on a pipe (grep, head, tail, wc, sort, uniq, cut).
bool IsPipeFilterProgram(std::string_view program);

// `args`: the words after the program name. Only for IsKnownReader programs.
ReaderCall AnalyzeReader(std::string_view program, const std::vector<ReaderArg>& args);

// A filter, given its analysis: it reads nothing but standard input, writes
// nothing and runs nothing.
bool IsPureFilter(const ReaderCall& call);

}  // namespace minimal::tools_bash
