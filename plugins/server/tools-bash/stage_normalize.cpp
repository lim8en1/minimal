#include "stage_normalize.hpp"
#include "policy.hpp"

#include <algorithm>
#include <array>
#include <optional>

namespace minimal::tools_bash {

namespace {

// Whitespace-split words with quotes and backslash escapes removed, as the
// shell removes them: `$'...'` and `$"..."` are quotes too (the `$` goes;
// an escape inside `$'...'` stays as written -- its C escapes are not
// decoded), and a backslash-newline is a line continuation that vanishes.
// Not a shell parser: `$VAR` stays literal, globs and braces stay literal.
// Good enough for the one question asked here -- "what program does this
// word name?".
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
            } else if (c == '\\' && ansi_c && i + 1 < stage.size()) {
                current += c;  // `\'` does not close the quote
                current += stage[++i];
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

// An empty word ('' or "") is skipped: `rm '' -rf /` is the `rm -rf /` a
// deny pattern names, not `rm  -rf /` with a double space it never matches.
std::string Join(const std::vector<std::string>& words, std::size_t from) {
    std::string out;
    for (std::size_t i = from; i < words.size(); ++i) {
        if (words[i].empty()) continue;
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

// `env -S 'rm -rf /'` / `--split-string=...`: env splits the value into the
// command it runs. The words of that command line (then whatever follows the
// value), or nullopt when env takes no split string here.
std::optional<std::vector<std::string>> EnvSplitString(const std::vector<std::string>& words,
                                                       std::size_t at) {
    for (std::size_t i = at + 1; i < words.size(); ++i) {
        const std::string& word = words[i];
        std::optional<std::string> value;
        std::size_t rest = i + 1;
        if (word == "-S" || word == "--split-string") {
            if (i + 1 >= words.size()) return std::nullopt;
            value = words[i + 1];
            rest = i + 2;
        } else if (word.starts_with("--split-string=")) {
            value = word.substr(std::string_view("--split-string=").size());
        } else if (word.starts_with("-S")) {
            value = word.substr(2);
        } else if (word == "-u" || word == "-C") {
            ++i;  // their value is no program
            continue;
        } else if (word.empty() || word[0] != '-') {
            if (word.find('=') == std::string::npos) return std::nullopt;  // the program
            continue;                                                     // VAR=value
        } else {
            continue;
        }
        std::vector<std::string> out = Words(*value);
        // The split line may start with its own NAME=value words, env's
        // environment as much as the ones before -S: not the program.
        const auto program = std::find_if(out.begin(), out.end(), [](const std::string& w) {
            return w.empty() || w.front() == '-' || w.find('=') == std::string::npos;
        });
        out.erase(out.begin(), program);
        out.insert(out.end(), words.begin() + static_cast<long>(rest), words.end());
        return out;
    }
    return std::nullopt;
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
        if (wrapper->name == "env") {
            if (auto split = EnvSplitString(words, at)) {
                words = std::move(*split);
                at = 0;
                continue;
            }
        }
        at = PeelWrapper(words, at, *wrapper);
    }
    return variants;
}

}  // namespace minimal::tools_bash
