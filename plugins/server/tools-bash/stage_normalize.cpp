#include "stage_normalize.hpp"
#include "policy.hpp"

#include <algorithm>
#include <array>
#include <cstdint>

namespace minimal::tools_bash {

namespace {

// The digits and widths below are bash's own (QUOTING, "ANSI-C Quoting":
// `\xHH` takes one or two hex digits, `\nnn` one to three octal ones,
// `\uHHHH` up to four hex digits and `\UHHHHHHHH` up to eight, encoded as
// UTF-8; `\cX` is the control character X & 0x1f), and UTF-8's.
// NOLINTBEGIN(readability-magic-numbers)
int HexValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// One escape inside `$'...'`, at stage[i] == '\\': the character it stands
// for, appended to `out`; returns the index of its last character. The C
// escapes bash decodes there -- `$'\x72m'` is `rm` -- and, for anything
// else, the backslash and character as written (a stricter spelling can
// only match fewer rules, never widen one).
std::size_t AnsiCEscape(std::string_view stage, std::size_t i, std::string& out) {
    if (i + 1 >= stage.size()) {
        out += '\\';
        return i;
    }
    const char c = stage[i + 1];
    switch (c) {
        case 'a': out += '\a'; return i + 1;
        case 'b': out += '\b'; return i + 1;
        case 'e':
        case 'E': out += '\x1b'; return i + 1;
        case 'f': out += '\f'; return i + 1;
        case 'n': out += '\n'; return i + 1;
        case 'r': out += '\r'; return i + 1;
        case 't': out += '\t'; return i + 1;
        case 'v': out += '\v'; return i + 1;
        case '\\':
        case '\'':
        case '"':
        case '?': out += c; return i + 1;
        default: break;
    }
    if (c == 'u' || c == 'U') {
        std::uint32_t code = 0;
        std::size_t j = i + 2;
        const std::size_t width = c == 'u' ? 4 : 8;
        for (; j < stage.size() && j < i + 2 + width && HexValue(stage[j]) >= 0; ++j) {
            code = code * 16 + static_cast<std::uint32_t>(HexValue(stage[j]));
        }
        if (j == i + 2) {
            out += '\\';
            out += c;
            return i + 1;
        }
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | ((code >> 18) & 0x07));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
        return j - 1;
    }
    if (c == 'c' && i + 2 < stage.size()) {
        out += static_cast<char>(stage[i + 2] & 0x1F);
        return i + 2;
    }
    if (c == 'x') {
        int value = 0;
        std::size_t j = i + 2;
        for (; j < stage.size() && j < i + 4 && HexValue(stage[j]) >= 0; ++j) {
            value = value * 16 + HexValue(stage[j]);
        }
        if (j == i + 2) {
            out += "\\x";
            return i + 1;
        }
        out += static_cast<char>(value);
        return j - 1;
    }
    if (c >= '0' && c <= '7') {
        int value = 0;
        std::size_t j = i + 1;
        for (; j < stage.size() && j < i + 4 && stage[j] >= '0' && stage[j] <= '7'; ++j) {
            value = value * 8 + (stage[j] - '0');
        }
        out += static_cast<char>(value);
        return j - 1;
    }
    out += '\\';
    out += c;
    return i + 1;
}
// NOLINTEND(readability-magic-numbers)

// Whitespace-split words with quotes and backslash escapes removed, as the
// shell removes them: `$'...'` and `$"..."` are quotes too (the `$` goes,
// and `$'...'` decodes its C escapes), and a backslash-newline is a line
// continuation that vanishes. Not a shell parser: `$VAR` stays literal,
// globs and braces stay literal. Good enough for the one question asked
// here -- "what program does this word name?".
std::vector<std::string> Words(std::string_view stage) {
    std::vector<std::string> words;
    std::string current;
    bool in_word = false;
    char quote = 0;
    bool ansi_c = false;  // the open single quote is `$'`
    for (std::size_t i = 0; i < stage.size(); ++i) {
        const char c = stage[i];
        if (quote != 0) {
            if (c == quote) {
                quote = 0;
                ansi_c = false;
            } else if (c == '\\' && ansi_c) {
                i = AnsiCEscape(stage, i, current);
            } else if (c == '\\' && quote == '"' && i + 1 < stage.size()) {
                if (stage[i + 1] != '\n') current += stage[i + 1];
                ++i;
            } else {
                current += c;
            }
            continue;
        }
        if (c == '$' && i + 1 < stage.size() && (stage[i + 1] == '\'' || stage[i + 1] == '"')) {
            quote = stage[++i];
            ansi_c = quote == '\'';
            in_word = true;
        } else if (c == '\'' || c == '"') {
            quote = c;
            in_word = true;
        } else if (c == '\\' && i + 1 < stage.size() && stage[i + 1] == '\n') {
            ++i;  // a line continuation: nothing, not even a word break
        } else if (c == '\\' && i + 1 < stage.size()) {
            current += stage[++i];
            in_word = true;
        } else if (c == ' ' || c == '\t' || c == '\n') {
            if (in_word) words.push_back(std::move(current));
            current.clear();
            in_word = false;
        } else {
            current += c;
            in_word = true;
        }
    }
    if (in_word) words.push_back(std::move(current));
    return words;
}

std::string Join(const std::vector<std::string>& words, std::size_t from) {
    std::string out;
    for (std::size_t i = from; i < words.size(); ++i) {
        if (!out.empty()) out += ' ';
        out += words[i];
    }
    return out;
}

std::string Basename(const std::string& word) {
    const auto slash = word.find_last_of('/');
    return slash == std::string::npos || slash + 1 == word.size() ? word : word.substr(slash + 1);
}

// Wrappers: programs whose job is to run their argument as a program. For
// each, the flags that CONSUME the next word, so peeling does not mistake a
// flag's value for the wrapped program.
struct Wrapper {
    std::string_view name;
    // Capacity, not policy: the longest wrapper's flag list fits.
    std::array<std::string_view, 8> value_flags;  // NOLINT(readability-magic-numbers)
    // Positional words the wrapper itself takes before the program
    // (timeout's duration).
    int leading_args = 0;
};

constexpr std::array<Wrapper, 13> kWrappers{{
    {"sudo", {"-u", "-g", "-h", "-p", "-C", "-D", "-r", "-t"}, 0},
    {"doas", {"-u", "-C", "", "", "", "", "", ""}, 0},
    {"env", {"-u", "-C", "-S", "", "", "", "", ""}, 0},
    {"command", {"", "", "", "", "", "", "", ""}, 0},
    {"builtin", {"", "", "", "", "", "", "", ""}, 0},
    {"exec", {"-a", "", "", "", "", "", "", ""}, 0},
    {"nice", {"-n", "", "", "", "", "", "", ""}, 0},
    {"nohup", {"", "", "", "", "", "", "", ""}, 0},
    {"time", {"-f", "-o", "", "", "", "", "", ""}, 0},
    {"timeout", {"-s", "-k", "", "", "", "", "", ""}, 1},
    {"stdbuf", {"-i", "-o", "-e", "", "", "", "", ""}, 0},
    {"ionice", {"-c", "-n", "-p", "", "", "", "", ""}, 0},
    {"xargs", {"-I", "-n", "-P", "-L", "-d", "-s", "-E", "-a"}, 0},
}};

const Wrapper* FindWrapper(const std::string& program) {
    for (const auto& wrapper : kWrappers) {
        if (wrapper.name == program) return &wrapper;
    }
    return nullptr;
}

// Index of the wrapped program's word, or words.size() when there is none.
std::size_t PeelWrapper(const std::vector<std::string>& words, std::size_t at,
                        const Wrapper& wrapper) {
    std::size_t i = at + 1;
    int leading = wrapper.leading_args;
    while (i < words.size()) {
        const std::string& word = words[i];
        if (word == "--") return i + 1;
        if (!word.empty() && word[0] == '-') {
            // `command -v bash` / `-V` asks where bash is; it runs nothing,
            // so there is no wrapped program to peel to.
            if (wrapper.name == "command" && word.find_first_of("vV") != std::string::npos) {
                return words.size();
            }
            const bool takes_value =
                std::find(wrapper.value_flags.begin(), wrapper.value_flags.end(), word) !=
                wrapper.value_flags.end();
            i += takes_value ? 2 : 1;
            continue;
        }
        // env's VAR=value assignments precede the program.
        if (wrapper.name == "env" && word.find('=') != std::string::npos) {
            ++i;
            continue;
        }
        if (leading > 0) {
            --leading;
            ++i;
            continue;
        }
        return i;
    }
    return words.size();
}

// git's global options sit before the subcommand (`git -C dir push`): the
// index of the subcommand's word, past them and the values they take. git
// matches these options exactly (no abbreviations), so the list is whole;
// `--exec-path` takes a value only as `--exec-path=x`, but counting the next
// word as one can only drop a variant of a git that prints and exits.
std::size_t GitSubcommand(const std::vector<std::string>& words, std::size_t at) {
    static constexpr std::array<std::string_view, 9> kTakesValue{
        "-C",          "-c",           "--git-dir",      "--work-tree", "--namespace",
        "--config-env", "--exec-path", "--super-prefix", "--attr-source"};
    std::size_t i = at + 1;
    while (i < words.size() && !words[i].empty() && words[i][0] == '-') {
        const bool takes_value =
            std::find(kTakesValue.begin(), kTakesValue.end(), words[i]) != kTakesValue.end();
        i += takes_value ? 2 : 1;
    }
    return i;
}

// The shells a script can be piped into.
bool IsShell(std::string_view program) {
    return program == "sh" || program == "bash" || program == "zsh" || program == "dash" ||
           program == "ksh";
}

// Whether a shell's words leave it reading its script from stdin: no `-c`
// (a command string) and no operand (a script file), or `-s`, which reads
// stdin whatever follows. Options are `-x`/`+x` and clusters (`-eu`), with
// `-o`/`+o`/`-O` taking the next word as their name, and long ones
// (`--norc`; `--rcfile`/`--init-file` take a value). `-` and `--` end the
// options: an operand after them is still a script file (`sh - x` runs x).
bool ReadsScriptFromStdin(const std::vector<std::string>& words, std::size_t at) {
    for (std::size_t i = at + 1; i < words.size(); ++i) {
        const std::string& word = words[i];
        if (word == "-" || word == "--") return i + 1 >= words.size();
        if (word.size() > 2 && word[0] == '-' && word[1] == '-') {
            if (word == "--rcfile" || word == "--init-file") ++i;
            continue;
        }
        if (word.size() > 1 && (word[0] == '-' || word[0] == '+')) {
            if (word[0] == '-' && word.find('c') != std::string::npos) return false;
            if (word[0] == '-' && word.find('s') != std::string::npos) return true;
            if (word.back() == 'o' || word.back() == 'O') ++i;
            continue;
        }
        return false;
    }
    return true;
}

}  // namespace

std::vector<std::string> NormalizedStageVariants(std::string_view stage) {
    std::vector<std::string> variants;
    const std::string original(stage);
    auto add = [&](std::string variant) {
        if (variant.empty() || variant == original) return;
        if (std::find(variants.begin(), variants.end(), variant) != variants.end()) return;
        variants.push_back(std::move(variant));
    };

    std::vector<std::string> words = Words(stage);
    std::size_t at = 0;
    // Bounded: wrappers nest (`sudo env X=1 nice rm`), but never deeply.
    for (int depth = 0; depth < kMaxWrapperPeelDepth && at < words.size(); ++depth) {
        add(Join(words, at));  // unquoted spelling
        std::vector<std::string> by_basename(words.begin() + static_cast<long>(at), words.end());
        by_basename[0] = Basename(by_basename[0]);
        add(Join(by_basename, 0));  // `/bin/rm x` -> `rm x`

        if (by_basename[0] == "git") {
            // `git -C dir push` -> `git push`, for rules on `git push*`.
            const std::size_t sub = GitSubcommand(words, at);
            if (sub > at + 1 && sub < words.size()) add("git " + Join(words, sub));
            break;
        }
        if (IsShell(by_basename[0])) {
            // `curl ... | sh -x`: the bare shell, for rules on `sh`.
            if (ReadsScriptFromStdin(words, at)) add(by_basename[0]);
            break;
        }
        const Wrapper* wrapper = FindWrapper(Basename(words[at]));
        if (wrapper == nullptr) break;
        at = PeelWrapper(words, at, *wrapper);
    }
    return variants;
}

}  // namespace minimal::tools_bash
