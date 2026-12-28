#include "reader_operands.hpp"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace minimal::tools_bash {
namespace {

using Kind = ReaderArg::Kind;

bool In(std::string_view word, std::initializer_list<std::string_view> set) {
    return std::find(set.begin(), set.end(), word) != set.end();
}

// What a value-taking option's value is to the reader.
enum class ValueRole {
    kOther,          // a count, a pattern, a delimiter: not a path
    kPattern,        // grep's pattern: the first operand is then a file
    kRead,           // a file it reads
    kPatternFile,    // grep -f: a file it reads, and the pattern source
    kNameList,       // --files0-from: a file of names it reads -- all unknown
    kWrite,          // a file it writes (sort -o)
    kWriteUnknown,   // a directory it writes into (sort -T)
    kRuns,           // a program it runs (sort --compress-program)
    kDirectories,    // grep -d/--directories: `recurse` makes it recursive
    kInclude,        // grep --include: only names matching it are read
    kExclude,        // grep --exclude: names matching it are not read
    kExcludeDir,     // grep --exclude-dir: directories matching it are not walked
};

// One reader's option grammar: the options that take a value, short and
// long, with what that value is. Everything else is a flag.
struct Grammar {
    std::vector<std::pair<char, ValueRole>> short_values;
    std::vector<std::pair<std::string_view, ValueRole>> long_values;
    std::vector<char> short_recursive;
    std::vector<std::string_view> long_recursive;
};

const Grammar* GrammarOf(std::string_view program) {
    static const Grammar kGrep{
        {{'e', ValueRole::kPattern},
         {'f', ValueRole::kPatternFile},
         {'m', ValueRole::kOther},
         {'A', ValueRole::kOther},
         {'B', ValueRole::kOther},
         {'C', ValueRole::kOther},
         {'d', ValueRole::kDirectories},
         {'D', ValueRole::kOther}},
        {{"regexp", ValueRole::kPattern},
         {"file", ValueRole::kPatternFile},
         {"max-count", ValueRole::kOther},
         {"after-context", ValueRole::kOther},
         {"before-context", ValueRole::kOther},
         {"context", ValueRole::kOther},
         {"directories", ValueRole::kDirectories},
         {"devices", ValueRole::kOther},
         {"include", ValueRole::kInclude},
         {"exclude", ValueRole::kExclude},
         {"exclude-dir", ValueRole::kExcludeDir},
         {"exclude-from", ValueRole::kRead},
         {"label", ValueRole::kOther},
         {"binary-files", ValueRole::kOther},
         {"group-separator", ValueRole::kOther}},
        {'r', 'R'},
        {"recursive", "dereference-recursive"}};
    static const Grammar kHeadTail{{{'n', ValueRole::kOther}, {'c', ValueRole::kOther}},
                                   {{"lines", ValueRole::kOther}, {"bytes", ValueRole::kOther}},
                                   {},
                                   {}};
    static const Grammar kWc{{}, {{"files0-from", ValueRole::kNameList}}, {}, {}};
    static const Grammar kNone{{}, {}, {}, {}};
    static const Grammar kSort{
        {{'k', ValueRole::kOther},
         {'t', ValueRole::kOther},
         {'o', ValueRole::kWrite},
         {'T', ValueRole::kWriteUnknown},
         {'S', ValueRole::kOther}},
        {{"key", ValueRole::kOther},
         {"field-separator", ValueRole::kOther},
         {"output", ValueRole::kWrite},
         {"temporary-directory", ValueRole::kWriteUnknown},
         {"buffer-size", ValueRole::kOther},
         {"parallel", ValueRole::kOther},
         {"batch-size", ValueRole::kOther},
         {"sort", ValueRole::kOther},
         {"compress-program", ValueRole::kRuns},
         {"files0-from", ValueRole::kNameList},
         {"random-source", ValueRole::kRead}},
        {},
        {}};
    static const Grammar kUniq{{{'f', ValueRole::kOther},
                                {'s', ValueRole::kOther},
                                {'w', ValueRole::kOther}},
                               {{"skip-fields", ValueRole::kOther},
                                {"skip-chars", ValueRole::kOther},
                                {"check-chars", ValueRole::kOther}},
                               {},
                               {}};
    static const Grammar kCut{{{'b', ValueRole::kOther},
                               {'c', ValueRole::kOther},
                               {'f', ValueRole::kOther},
                               {'d', ValueRole::kOther}},
                              {{"bytes", ValueRole::kOther},
                               {"characters", ValueRole::kOther},
                               {"fields", ValueRole::kOther},
                               {"delimiter", ValueRole::kOther},
                               {"output-delimiter", ValueRole::kOther}},
                              {},
                              {}};
    if (In(program, {"grep", "egrep", "fgrep"})) return &kGrep;
    if (In(program, {"head", "tail"})) return &kHeadTail;
    if (program == "wc") return &kWc;
    if (In(program, {"cat", "ls"})) return &kNone;
    if (program == "sort") return &kSort;
    if (program == "uniq") return &kUniq;
    if (program == "cut") return &kCut;
    return nullptr;
}

bool IsGrep(std::string_view program) { return In(program, {"grep", "egrep", "fgrep"}); }

// `-5`, `+5`: head's and tail's obsolete count, not an operand.
bool IsLegacyCount(std::string_view program, std::string_view word) {
    if (!In(program, {"head", "tail"}) || word.size() < 2) return false;
    if (word[0] != '-' && !(word[0] == '+' && program == "tail")) return false;
    return std::all_of(word.begin() + 1, word.end(), [](char c) { return c >= '0' && c <= '9'; });
}

void ApplyValue(ValueRole role, const ReaderArg& value, ReaderCall& call, bool& pattern_given,
                bool& recursive) {
    switch (role) {
        case ValueRole::kOther: break;
        case ValueRole::kPattern: pattern_given = true; break;
        case ValueRole::kPatternFile:
            pattern_given = true;
            call.reads.push_back(value);
            break;
        case ValueRole::kRead: call.reads.push_back(value); break;
        case ValueRole::kNameList:
            call.reads.push_back(value);
            call.reads_unknown = true;
            break;
        case ValueRole::kWrite: call.writes.push_back(value); break;
        case ValueRole::kWriteUnknown: call.writes_unknown = true; break;
        case ValueRole::kRuns: call.runs_unknown = true; break;
        case ValueRole::kDirectories:
            if (value.kind != Kind::kLiteral || value.text == "recurse") recursive = true;
            break;
        // A filter it cannot read leaves more read, never less: dropped.
        case ValueRole::kInclude:
            if (value.kind != Kind::kComputed) call.include.push_back(value.text);
            break;
        case ValueRole::kExclude:
            if (value.kind != Kind::kComputed) call.exclude.push_back(value.text);
            break;
        case ValueRole::kExcludeDir:
            if (value.kind != Kind::kComputed) call.exclude_dir.push_back(value.text);
            break;
    }
}

ReaderCall AnalyzeGeneric(std::string_view program, const Grammar& grammar,
                          const std::vector<ReaderArg>& args) {
    ReaderCall call;
    bool options_done = false;
    bool pattern_given = false;
    bool recursive = false;
    std::vector<ReaderArg> operands;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const ReaderArg& arg = args[i];
        if (arg.kind == Kind::kComputed) {
            call.reads_unknown = true;  // any number of words, options or files
            continue;
        }
        // An option word with a wildcard (`--include=*.cpp`) names no file
        // the shell could match; it reaches the program as written.
        const bool literal = arg.kind == Kind::kLiteral ||
                             (arg.kind == Kind::kGlob && arg.text.size() > 1 && arg.text[0] == '-');
        const std::string& text = arg.text;
        if (!options_done && literal && text == "--") {
            options_done = true;
            continue;
        }
        if (!options_done && literal && text.size() > 2 && text.compare(0, 2, "--") == 0) {
            const auto eq = text.find('=');
            const std::string name = text.substr(2, eq == std::string::npos ? eq : eq - 2);
            if (std::find(grammar.long_recursive.begin(), grammar.long_recursive.end(), name) !=
                grammar.long_recursive.end()) {
                recursive = true;
            }
            for (const auto& [option, role] : grammar.long_values) {
                if (option != name) continue;
                ReaderArg value;
                if (eq != std::string::npos) {
                    value = {text.substr(eq + 1), Kind::kLiteral};
                } else if (i + 1 < args.size()) {
                    value = args[++i];
                    // An unquoted glob or expansion may be several words: the
                    // rest would be operands nobody named.
                    if (value.kind == Kind::kComputed || value.kind == Kind::kGlob) {
                        call.reads_unknown = true;
                    }
                } else {
                    break;
                }
                ApplyValue(role, value, call, pattern_given, recursive);
                break;
            }
            continue;
        }
        if (!options_done && literal && IsLegacyCount(program, text)) continue;
        if (!options_done && literal && text.size() > 1 && text[0] == '-') {
            for (std::size_t j = 1; j < text.size(); ++j) {
                const char c = text[j];
                if (std::find(grammar.short_recursive.begin(), grammar.short_recursive.end(), c) !=
                    grammar.short_recursive.end()) {
                    recursive = true;
                }
                const auto value_of = std::find_if(
                    grammar.short_values.begin(), grammar.short_values.end(),
                    [c](const auto& entry) { return entry.first == c; });
                if (value_of == grammar.short_values.end()) continue;
                ReaderArg value;
                if (j + 1 < text.size()) {
                    value = {text.substr(j + 1), Kind::kLiteral};
                } else if (i + 1 < args.size()) {
                    value = args[++i];
                    // An unquoted glob or expansion may be several words: the
                    // rest would be operands nobody named.
                    if (value.kind == Kind::kComputed || value.kind == Kind::kGlob) {
                        call.reads_unknown = true;
                    }
                } else {
                    break;
                }
                ApplyValue(value_of->second, value, call, pattern_given, recursive);
                break;
            }
            continue;
        }
        operands.push_back(arg);
    }

    // grep's first operand is its pattern, unless -e or -f gave one. An
    // unquoted glob there expands to words nobody can count.
    if (IsGrep(program) && !pattern_given && !operands.empty()) {
        if (operands.front().kind == Kind::kGlob) call.reads_unknown = true;
        operands.erase(operands.begin());
    }
    // uniq's operands are an input and an output.
    if (program == "uniq" && operands.size() >= 2) {
        call.writes.push_back(operands[1]);
        if (operands.size() > 2) call.reads_unknown = true;
        operands.resize(1);
    }
    bool stdin_operand = false;
    for (const auto& operand : operands) {
        if (operand.kind == Kind::kLiteral && operand.text == "-") {
            stdin_operand = true;
            continue;
        }
        call.reads.push_back(operand);
    }
    const bool has_file_operand =
        std::any_of(operands.begin(), operands.end(), [](const ReaderArg& operand) {
            return !(operand.kind == Kind::kLiteral && operand.text == "-");
        });
    call.recursive = IsGrep(program) && recursive;
    if (!has_file_operand) {
        if (program == "ls" || (IsGrep(program) && recursive)) {
            call.reads.push_back({".", Kind::kLiteral});
        } else {
            call.reads_stdin = true;
        }
    }
    if (stdin_operand) call.reads_stdin = true;
    return call;
}

// find: its start paths, then an expression whose actions may run a
// program (-exec, -ok), delete (-delete) or write a file (-fprint).
ReaderCall AnalyzeFind(const std::vector<ReaderArg>& args) {
    ReaderCall call;
    std::size_t i = 0;
    bool start_paths = false;
    // Options before the start paths: -H -L -P (and BSD's -E -X -d -s -x)
    // are flags; BSD's `-f path` names a start path; GNU's -D and -O take
    // a value.
    // GNU's -O takes its level attached (`-O2`); -D its options, attached
    // or as the next word.
    const auto is_pre_option = [](const ReaderArg& arg) {
        if (arg.kind != Kind::kLiteral) return false;
        return In(arg.text, {"-H", "-L", "-P", "-E", "-X", "-d", "-s", "-x", "-f", "-D"}) ||
               (arg.text.size() > 2 && (arg.text.compare(0, 2, "-O") == 0 ||
                                        arg.text.compare(0, 2, "-D") == 0));
    };
    while (i < args.size() && is_pre_option(args[i])) {
        if ((args[i].text == "-f" || args[i].text == "-D") && i + 1 < args.size()) {
            const ReaderArg& value = args[++i];
            if (value.kind == Kind::kComputed || value.kind == Kind::kGlob) {
                // Could split into start paths and expression words.
                call.reads_unknown = true;
                call.runs_unknown = true;
                call.writes_unknown = true;
            } else if (args[i - 1].text == "-f") {
                call.reads.push_back(value);
                start_paths = true;
            }
        }
        ++i;
    }
    const auto expression_starts = [](const ReaderArg& arg) {
        if (arg.kind != Kind::kLiteral || arg.text.empty()) return false;
        return arg.text[0] == '-' || In(arg.text, {"(", ")", "!", ","});
    };
    for (; i < args.size() && !expression_starts(args[i]); ++i) {
        if (args[i].kind == Kind::kComputed) {
            // Could expand to more start paths, or to an expression -- an
            // -exec or a -delete among it.
            call.reads_unknown = true;
            call.runs_unknown = true;
            call.writes_unknown = true;
            continue;
        }
        call.reads.push_back(args[i]);
        start_paths = true;
    }
    if (!start_paths) call.reads.push_back({".", Kind::kLiteral});
    for (; i < args.size(); ++i) {
        const ReaderArg& arg = args[i];
        if (arg.kind == Kind::kComputed) {
            // Could be any action, -exec and -delete included.
            call.reads_unknown = true;
            call.runs_unknown = true;
            continue;
        }
        if (arg.kind != Kind::kLiteral) continue;
        if (In(arg.text, {"-exec", "-execdir", "-ok", "-okdir"})) {
            std::vector<ReaderArg> command;
            bool terminated = false;
            for (++i; i < args.size(); ++i) {
                // `;` ends the command; `+` does only right after `{}`.
                if (args[i].kind == Kind::kLiteral &&
                    (args[i].text == ";" ||
                     (args[i].text == "+" && !command.empty() && command.back().text == "{}"))) {
                    terminated = true;
                    break;
                }
                command.push_back(args[i]);
            }
            if (!terminated || command.empty()) {
                call.runs_unknown = true;
            } else {
                call.runs.push_back(std::move(command));
            }
        } else if (arg.text == "-delete") {
            call.writes_unknown = true;
        } else if (In(arg.text, {"-fprint", "-fprint0", "-fls", "-fprintf"})) {
            if (i + 1 < args.size()) {
                call.writes.push_back(args[++i]);
            } else {
                call.writes_unknown = true;
            }
            if (arg.text == "-fprintf") ++i;  // its format
        } else if (arg.text == "-files0-from") {
            if (i + 1 < args.size()) call.reads.push_back(args[++i]);
            call.reads_unknown = true;
        }
    }
    return call;
}

}  // namespace

bool IsKnownReader(std::string_view program) {
    return program == "find" || GrammarOf(program) != nullptr;
}

bool IsPipeFilterProgram(std::string_view program) {
    return In(program, {"grep", "egrep", "fgrep", "head", "tail", "wc", "sort", "uniq", "cut"});
}

ReaderCall AnalyzeReader(std::string_view program, const std::vector<ReaderArg>& args) {
    if (program == "find") return AnalyzeFind(args);
    const Grammar* grammar = GrammarOf(program);
    if (grammar == nullptr) return {};
    return AnalyzeGeneric(program, *grammar, args);
}

bool IsPureFilter(const ReaderCall& call) {
    return call.reads_stdin && call.reads.empty() && !call.reads_unknown && call.writes.empty() &&
           !call.writes_unknown && call.runs.empty() && !call.runs_unknown;
}

}  // namespace minimal::tools_bash
