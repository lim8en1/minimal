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
    kPatternFile,    // grep -f: a file it reads, and the pattern source
    kWrite,          // a file it writes (sort -o)
    kDirectories,    // grep -d/--directories: `recurse` makes it recursive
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
         {"include", ValueRole::kOther},
         {"exclude", ValueRole::kOther},
         {"exclude-dir", ValueRole::kOther},
         {"label", ValueRole::kOther},
         {"binary-files", ValueRole::kOther},
         {"group-separator", ValueRole::kOther}},
        {'r', 'R'},
        {"recursive", "dereference-recursive"}};
    static const Grammar kHeadTail{{{'n', ValueRole::kOther}, {'c', ValueRole::kOther}},
                                   {{"lines", ValueRole::kOther}, {"bytes", ValueRole::kOther}},
                                   {},
                                   {}};
    static const Grammar kNone{{}, {}, {}, {}};
    static const Grammar kSort{
        {{'k', ValueRole::kOther},
         {'t', ValueRole::kOther},
         {'o', ValueRole::kWrite},
         {'T', ValueRole::kWrite},  // its temp files go there
         {'S', ValueRole::kOther}},
        {{"key", ValueRole::kOther},
         {"field-separator", ValueRole::kOther},
         {"output", ValueRole::kWrite},
         {"temporary-directory", ValueRole::kWrite},
         {"buffer-size", ValueRole::kOther},
         {"parallel", ValueRole::kOther},
         {"batch-size", ValueRole::kOther},
         {"sort", ValueRole::kOther}},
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
    if (In(program, {"cat", "ls", "wc"})) return &kNone;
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
        case ValueRole::kWrite: call.writes.push_back(value); break;
        case ValueRole::kDirectories:
            if (value.kind != Kind::kLiteral || value.text == "recurse") recursive = true;
            break;
    }
}

// Whether some option or operand makes this reader write a file.
bool CanWrite(std::string_view program, const Grammar& grammar) {
    const auto writes = [](const auto& entry) { return entry.second == ValueRole::kWrite; };
    return program == "uniq" ||
           std::any_of(grammar.short_values.begin(), grammar.short_values.end(), writes) ||
           std::any_of(grammar.long_values.begin(), grammar.long_values.end(), writes);
}

ReaderCall AnalyzeGeneric(std::string_view program, const Grammar& grammar,
                          const std::vector<ReaderArg>& args) {
    ReaderCall call;
    bool options_done = false;
    bool pattern_given = false;
    bool recursive = false;
    std::vector<ReaderArg> operands;
    // An unquoted expansion anywhere -- an operand or an option's value
    // (`sort -k $K`) -- may be any number of words: a write option or uniq's
    // output among them.
    if (CanWrite(program, grammar) &&
        std::any_of(args.begin(), args.end(),
                    [](const ReaderArg& arg) { return arg.kind == Kind::kComputed; })) {
        call.writes_unknown = true;
    }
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
            call.long_option = true;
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
                    // Glued to a glob word, the value is one too: the shell
                    // expands the whole word.
                    value = {text.substr(eq + 1), arg.kind};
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
                    value = {text.substr(j + 1), arg.kind};  // a glob stays one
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

// find: its start paths, then an expression. Of the expression only the
// actions that write are read: -delete (under the start paths, judged as
// writes of them) and -fprint and its kin (the file they name). -exec and
// -ok are left to deny patterns (`"find* -exec*"`): what they run is a
// program, not a path.
ReaderCall AnalyzeFind(const std::vector<ReaderArg>& args) {
    ReaderCall call;
    std::size_t i = 0;
    // Options before the start paths are flags (-H -L -P, BSD's -E -X -d -s
    // -x -f, GNU's -D and -O), GNU's `-D` with its debug options as the
    // next word.
    while (i < args.size() && args[i].kind == Kind::kLiteral && args[i].text.size() > 1 &&
           args[i].text[0] == '-' &&
           (In(args[i].text, {"-H", "-L", "-P", "-E", "-X", "-d", "-s", "-x", "-f"}) ||
            args[i].text.compare(0, 2, "-O") == 0 || args[i].text.compare(0, 2, "-D") == 0)) {
        i += args[i].text == "-D" && i + 1 < args.size() ? 2 : 1;
    }
    const auto expression_starts = [](const ReaderArg& arg) {
        if (arg.kind != Kind::kLiteral || arg.text.empty()) return false;
        return arg.text[0] == '-' || In(arg.text, {"(", ")", "!", ","});
    };
    // An unquoted expansion, among the start paths or in the expression,
    // may be any number of words and any action, -delete and -fprint among
    // them: what the call reads and writes is unknown.
    if (std::any_of(args.begin(), args.end(),
                    [](const ReaderArg& arg) { return arg.kind == Kind::kComputed; })) {
        call.reads_unknown = true;
        call.writes_unknown = true;
    }
    std::vector<ReaderArg> starts;
    for (; i < args.size() && !expression_starts(args[i]); ++i) starts.push_back(args[i]);
    if (starts.empty()) starts.push_back({".", Kind::kLiteral});
    call.reads = starts;
    for (; i < args.size(); ++i) {
        const ReaderArg& arg = args[i];
        if (arg.kind != Kind::kLiteral) continue;
        if (arg.text == "-delete") {
            call.writes.insert(call.writes.end(), starts.begin(), starts.end());
        } else if (In(arg.text, {"-fprint", "-fprint0", "-fls", "-fprintf"}) &&
                   i + 1 < args.size()) {
            call.writes.push_back(args[++i]);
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
           !call.writes_unknown && !call.long_option;
}

}  // namespace minimal::tools_bash
