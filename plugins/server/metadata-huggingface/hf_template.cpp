#include "hf_template.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "policy.hpp"

namespace minimal::metadata_huggingface {

using nlohmann::json;

namespace {

// The effort words a ladder may hold, lowest first: llama.cpp's own list of
// the levels it hands a template, which is also core's effort vocabulary.
constexpr std::array<std::string_view, 7> kEffortWords = {"none", "minimal", "low", "medium",
                                                          "high", "xhigh", "max"};

struct Token {
    enum class Kind { kIdent, kString, kOp, kOther };
    Kind kind = Kind::kOther;
    std::string text;
};

// ASCII only, whatever the locale: Jinja identifiers are.
bool IdentStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool IdentChar(char c) { return IdentStart(c) || (c >= '0' && c <= '9'); }
bool Space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

// A quoted literal starting at `at` (the quote): its value, and where the
// scan resumes. An unterminated one runs to the end.
std::size_t ScanString(std::string_view code, std::size_t at, std::string* value) {
    const char quote = code[at];
    std::size_t i = at + 1;
    for (; i < code.size() && code[i] != quote; ++i) {
        if (code[i] == '\\' && i + 1 < code.size()) ++i;
        if (value != nullptr) value->push_back(code[i]);
    }
    return std::min(i + 1, code.size());
}

std::vector<Token> Lex(std::string_view code) {
    std::vector<Token> tokens;
    for (std::size_t i = 0; i < code.size();) {
        const char c = code[i];
        if (Space(c)) {
            ++i;
        } else if (IdentStart(c)) {
            std::size_t end = i;
            while (end < code.size() && IdentChar(code[end])) ++end;
            tokens.push_back({Token::Kind::kIdent, std::string(code.substr(i, end - i))});
            i = end;
        } else if (c == '\'' || c == '"') {
            Token token{Token::Kind::kString, {}};
            i = ScanString(code, i, &token.text);
            tokens.push_back(std::move(token));
        } else if (i + 1 < code.size() && (code.substr(i, 2) == "==" || code.substr(i, 2) == "!=")) {
            tokens.push_back({Token::Kind::kOp, std::string(code.substr(i, 2))});
            i += 2;
        } else {
            tokens.push_back({Token::Kind::kOp, std::string(1, c)});
            ++i;
        }
    }
    return tokens;
}

// A block's code without its whitespace-control marks ({%- ... -%}), which
// are delimiters, not operators, and the spaces around it.
std::string_view WithoutWhitespaceControl(std::string_view code) {
    const auto mark = [](char c) { return c == '-' || c == '+'; };
    if (!code.empty() && mark(code.front())) code.remove_prefix(1);
    while (!code.empty() && Space(code.back())) code.remove_suffix(1);
    if (!code.empty() && mark(code.back())) code.remove_suffix(1);
    while (!code.empty() && Space(code.front())) code.remove_prefix(1);
    while (!code.empty() && Space(code.back())) code.remove_suffix(1);
    return code;
}

// Where the tag opening at `tag` ("{%") ends when it is {% endraw %} --
// whitespace control and spaces allowed, nothing else -- else npos. Reads
// only the tag's own few characters: a raw section of many "{%" costs one
// pass.
std::size_t EndRawTagEnd(std::string_view text, std::size_t tag) {
    constexpr std::string_view kEndRaw = "endraw";
    const auto mark = [](char c) { return c == '-' || c == '+'; };
    std::size_t k = tag + 2;
    if (k < text.size() && mark(text[k])) ++k;
    while (k < text.size() && Space(text[k])) ++k;
    if (text.substr(k, kEndRaw.size()) != kEndRaw) return std::string_view::npos;
    k += kEndRaw.size();
    while (k < text.size() && Space(text[k])) ++k;
    if (k < text.size() && mark(text[k])) ++k;
    return text.substr(k, 2) == "%}" ? k + 2 : std::string_view::npos;
}

struct CodeBlock {
    std::string_view code;
    bool statement = false;  // {% %}, not {{ }}
};

// The code of every {% statement %} and {{ expression }}, in order: text,
// {# comments #} and {% raw %} sections are what the template prints or
// ignores, not what it reads. A quote inside the code may hold a closing
// delimiter.
std::vector<CodeBlock> CodeBlocks(std::string_view text) {
    std::vector<CodeBlock> blocks;
    std::size_t i = 0;
    while (true) {
        const std::size_t open = text.find('{', i);
        if (open == std::string_view::npos || open + 1 >= text.size()) break;
        const char kind = text[open + 1];
        if (kind == '#') {
            const std::size_t close = text.find("#}", open + 2);
            if (close == std::string_view::npos) break;
            i = close + 2;
            continue;
        }
        if (kind != '%' && kind != '{') {
            i = open + 1;
            continue;
        }
        const char closer = kind == '%' ? '%' : '}';
        std::size_t j = open + 2;
        while (j + 1 < text.size() && !(text[j] == closer && text[j + 1] == '}')) {
            j = (text[j] == '\'' || text[j] == '"') ? ScanString(text, j, nullptr) : j + 1;
        }
        // An unterminated block runs to the end of the template.
        const bool closed = j + 1 < text.size();
        const std::size_t end = closed ? j : text.size();
        const CodeBlock block{WithoutWhitespaceControl(text.substr(open + 2, end - (open + 2))),
                              kind == '%'};
        if (!closed) {
            blocks.push_back(block);
            break;
        }
        i = j + 2;
        if (block.statement && block.code == "raw") {
            // Printed verbatim up to the {% endraw %} tag: text, however
            // code-like -- the word "endraw" in that text included.
            std::size_t after = std::string_view::npos;
            for (std::size_t tag = text.find("{%", i); tag != std::string_view::npos;
                 tag = text.find("{%", tag + 2)) {
                after = EndRawTagEnd(text, tag);
                if (after != std::string_view::npos) break;
            }
            if (after == std::string_view::npos) break;
            i = after;
            continue;
        }
        blocks.push_back(block);
    }
    return blocks;
}

bool Is(const std::vector<Token>& tokens, std::size_t i, std::string_view text) {
    return i < tokens.size() && tokens[i].kind != Token::Kind::kString && tokens[i].text == text;
}

// A pattern slot any string literal fills.
constexpr std::string_view kLiteral = "'";

// Whether `pattern` matches the tokens from `at` -- each slot an operator's
// or identifier's text, or kLiteral -- appending the literals' values to
// `literals`. The index after the match; nullopt when it does not match.
std::optional<std::size_t> Match(const std::vector<Token>& tokens, std::size_t at,
                                 std::initializer_list<std::string_view> pattern,
                                 std::vector<std::string>& literals) {
    std::vector<std::string> found;
    for (const std::string_view slot : pattern) {
        if (at >= tokens.size()) return std::nullopt;
        if (slot == kLiteral) {
            if (tokens[at].kind != Token::Kind::kString) return std::nullopt;
            found.push_back(tokens[at].text);
        } else if (!Is(tokens, at, slot)) {
            return std::nullopt;
        }
        ++at;
    }
    literals.insert(literals.end(), found.begin(), found.end());
    return at;
}

// A token that ends an operand: what may follow a compared value, or a
// named literal, without binding tighter than the comparison and so changing
// what is compared ('x' ~ y, y | reject(...), y[1:]).
bool EndsOperand(const std::vector<Token>& tokens, std::size_t at) {
    if (at >= tokens.size()) return true;
    if (tokens[at].kind == Token::Kind::kString) return false;
    const std::string& text = tokens[at].text;
    return text == ")" || text == "]" || text == "}" || text == "," || text == ":" || text == "and" ||
           text == "or" || text == "if" || text == "else";
}

// Whether the token at `i` starts an operand: what precedes it does not bind
// tighter than a comparison ('x' ~ reasoning_effort == 'low' compares the
// concatenation, not the variable).
bool StartsOperand(const std::vector<Token>& tokens, std::size_t i) {
    if (i == 0) return true;
    const Token& before = tokens[i - 1];
    if (before.kind == Token::Kind::kString) return false;
    const std::string& text = before.text;
    return text == "(" || text == "[" || text == "{" || text == "," || text == ":" || text == "=" ||
           text == "and" || text == "or" || text == "not" || text == "if" || text == "elif" ||
           text == "else";
}

// The string literals of `[ 'a', 'b' ]` or `( 'a', 'b' )` at `i`; nullopt
// when anything but literals is listed. `i` ends after the closing bracket.
// A parenthesized literal without a comma is a string, not a tuple: `in`
// on it would test for a substring ('high' in ('xhigh')).
std::optional<std::vector<std::string>> LiteralList(const std::vector<Token>& tokens, std::size_t& i) {
    if (!Is(tokens, i, "[") && !Is(tokens, i, "(")) return std::nullopt;
    const bool tuple = tokens[i].text == "(";
    const std::string_view closer = tuple ? ")" : "]";
    std::vector<std::string> values;
    bool comma = false;
    for (std::size_t at = i + 1; at < tokens.size(); ++at) {
        if (Is(tokens, at, closer)) {
            if (tuple && !comma) return std::nullopt;
            i = at + 1;
            return values;
        }
        if (tokens[at].kind != Token::Kind::kString) return std::nullopt;
        values.push_back(tokens[at].text);
        if (Is(tokens, at + 1, ",")) {
            comma = true;
            ++at;
        }
    }
    return std::nullopt;
}

// The keys of `{ 'a': value, 'b': value }` at `i` -- every key a string
// literal, every value any bracket-balanced expression; nullopt for anything
// else (a key that is a number or a variable says nothing about which words
// are in it). `i` ends after the closing brace.
std::optional<std::vector<std::string>> LiteralDictKeys(const std::vector<Token>& tokens, std::size_t& i) {
    if (!Is(tokens, i, "{")) return std::nullopt;
    std::vector<std::string> keys;
    std::size_t at = i + 1;
    while (!Is(tokens, at, "}")) {
        if (at >= tokens.size() || tokens[at].kind != Token::Kind::kString || !Is(tokens, at + 1, ":")) {
            return std::nullopt;
        }
        keys.push_back(tokens[at].text);
        at += 2;
        // The value: up to a comma or the closing brace at its own depth.
        const std::size_t start = at;
        std::size_t depth = 0;
        for (; at < tokens.size(); ++at) {
            if (tokens[at].kind == Token::Kind::kString) continue;
            const std::string& text = tokens[at].text;
            if (depth == 0 && (text == "," || text == "}")) break;
            if (text == "(" || text == "[" || text == "{") {
                ++depth;
            } else if (text == ")" || text == "]" || text == "}") {
                if (depth == 0) return std::nullopt;
                --depth;
            }
        }
        if (at >= tokens.size() || at == start) return std::nullopt;
        if (Is(tokens, at, ",")) ++at;
    }
    i = at + 1;
    return keys;
}

bool IsBoolean(const std::vector<Token>& tokens, std::size_t i) {
    return Is(tokens, i, "true") || Is(tokens, i, "false") || Is(tokens, i, "True") ||
           Is(tokens, i, "False");
}

// `| default('medium')` at `at` -- also with its second argument
// (`default('medium', true)`, `boolean=true`), which only says an empty value
// takes the default too -- appending the value to `defaults`. The index
// after it; nullopt when it is not there.
std::optional<std::size_t> DefaultCall(const std::vector<Token>& tokens, std::size_t at,
                                       std::vector<std::string>& defaults) {
    std::vector<std::string> value;
    const auto literal = Match(tokens, at, {"|", "default", "(", kLiteral}, value);
    if (!literal) return std::nullopt;
    std::size_t i = *literal;
    if (Is(tokens, i, ",")) {
        ++i;
        if (Is(tokens, i, "boolean") && Is(tokens, i + 1, "=")) i += 2;
        if (!IsBoolean(tokens, i)) return std::nullopt;
        ++i;
    }
    if (!Is(tokens, i, ")")) return std::nullopt;
    defaults.push_back(value.back());
    return i + 1;
}

// A variable at `i`: an identifier, not an attribute (message.name).
bool IsAnyVariable(const std::vector<Token>& tokens, std::size_t i) {
    return i < tokens.size() && tokens[i].kind == Token::Kind::kIdent && !(i > 0 && Is(tokens, i - 1, "."));
}

// The variable `name` at `i`, not an attribute (message.name) of that name.
bool IsVariable(const std::vector<Token>& tokens, std::size_t i, std::string_view name) {
    return IsAnyVariable(tokens, i) && tokens[i].text == name;
}

// The methods that change a list or dict in place: a named literal one of
// them is called on no longer holds only what it was set to.
bool Mutates(std::string_view method) {
    return method == "append" || method == "extend" || method == "insert" || method == "update" ||
           method == "setdefault" || method == "pop" || method == "popitem" || method == "clear" ||
           method == "remove";
}

// What the template's statements do with its names, across all of them.
struct Names {
    std::map<std::string, int> bindings;  // set, for, macro, call, with, import: each counts
    std::map<std::string, std::string> aliases;  // `set name = other [| default(...)]`: other
    std::map<std::string, std::vector<std::string>> literals;  // `set name = [...]` or `{...}`
    std::set<std::string> mutated;  // name.append(...) and the like
};

void Collect(const std::vector<Token>& tokens, bool statement, Names& names) {
    for (std::size_t i = 0; i + 2 < tokens.size(); ++i) {
        if (IsAnyVariable(tokens, i) && Is(tokens, i + 1, ".") && Mutates(tokens[i + 2].text)) {
            names.mutated.insert(tokens[i].text);
        }
    }
    if (!statement || tokens.empty()) return;
    if (Is(tokens, 0, "set")) {
        // The targets, up to `=` (a block {% set name %} has no `=`): an
        // attribute (set ns.name = ...) binds nothing.
        std::size_t eq = 1;
        while (eq < tokens.size() && !Is(tokens, eq, "=")) ++eq;
        for (std::size_t j = 1; j < eq; ++j) {
            if (IsAnyVariable(tokens, j) && !Is(tokens, j + 1, ".")) ++names.bindings[tokens[j].text];
        }
        if (eq != 2 || eq >= tokens.size() || !IsAnyVariable(tokens, 1)) return;
        const std::string& name = tokens[1].text;
        const std::size_t value = eq + 1;
        // set name = other, set name = other | default('x')
        if (IsAnyVariable(tokens, value)) {
            std::size_t end = value + 1;
            std::vector<std::string> unused;
            if (const auto after = DefaultCall(tokens, end, unused)) end = *after;
            if (end == tokens.size()) names.aliases[name] = tokens[value].text;
            return;
        }
        // set name = ['a', 'b'], ('a', 'b'), {'a': 1, 'b': 2}
        std::size_t end = value;
        auto values = LiteralList(tokens, end);
        if (!values) {
            end = value;
            values = LiteralDictKeys(tokens, end);
        }
        if (values && end == tokens.size()) names.literals[name] = std::move(*values);
        return;
    }
    if (Is(tokens, 0, "for")) {
        for (std::size_t j = 1; j < tokens.size() && !Is(tokens, j, "in"); ++j) {
            if (IsAnyVariable(tokens, j)) ++names.bindings[tokens[j].text];
        }
        return;
    }
    // A macro's or call block's parameters, a with block's or import's
    // names: every name in the header counts, which costs at most a name
    // that is only read there.
    if (Is(tokens, 0, "macro") || Is(tokens, 0, "call") || Is(tokens, 0, "with") ||
        Is(tokens, 0, "import") || Is(tokens, 0, "from")) {
        for (std::size_t j = 1; j < tokens.size(); ++j) {
            if (IsAnyVariable(tokens, j)) ++names.bindings[tokens[j].text];
        }
    }
}

// Which of a statement's tokens are names it binds rather than reads: a
// set's targets, a loop's variables, a macro's or call block's parameters
// (not their defaults), a with block's names (not their values), every name
// an import brings. What else the statement holds -- a loop's iterable and
// filter, a default, a value -- is read.
std::vector<bool> BindingPositions(const std::vector<Token>& tokens) {
    std::vector<bool> bound(tokens.size(), false);
    const auto variables = [&](std::size_t from, std::size_t to) {
        for (std::size_t j = from; j < to && j < tokens.size(); ++j) {
            if (IsAnyVariable(tokens, j) && !Is(tokens, j + 1, ".")) bound[j] = true;
        }
    };
    // A parenthesized parameter list opening at `open`: the names right
    // after its "(" or a "," at its own depth.
    const auto parameters = [&](std::size_t open) {
        std::size_t depth = 0;
        for (std::size_t j = open; j < tokens.size(); ++j) {
            if (tokens[j].kind == Token::Kind::kString) continue;
            const std::string& text = tokens[j].text;
            if (text == "(" || text == "[" || text == "{") {
                ++depth;
            } else if (text == ")" || text == "]" || text == "}") {
                if (depth <= 1) return;
                --depth;
            } else if (depth == 1 && IsAnyVariable(tokens, j) &&
                       (Is(tokens, j - 1, "(") || Is(tokens, j - 1, ","))) {
                bound[j] = true;
            }
        }
    };
    const auto find = [&](std::string_view text) {
        std::size_t j = 1;
        while (j < tokens.size() && !Is(tokens, j, text)) ++j;
        return j;
    };
    if (Is(tokens, 0, "set")) {
        // A block {% set name %} has no "=": its name, up to a filter.
        const std::size_t eq = find("=");
        variables(1, eq < tokens.size() ? eq : find("|"));
    } else if (Is(tokens, 0, "for")) {
        variables(1, find("in"));
    } else if (Is(tokens, 0, "macro")) {
        variables(1, 2);
        if (Is(tokens, 2, "(")) parameters(2);
    } else if (Is(tokens, 0, "call")) {
        if (Is(tokens, 1, "(")) parameters(1);
    } else if (Is(tokens, 0, "with")) {
        std::size_t depth = 0;
        for (std::size_t j = 1; j < tokens.size(); ++j) {
            if (tokens[j].kind == Token::Kind::kString) continue;
            const std::string& text = tokens[j].text;
            if (text == "(" || text == "[" || text == "{") ++depth;
            if ((text == ")" || text == "]" || text == "}") && depth > 0) --depth;
            if (depth == 0 && IsAnyVariable(tokens, j) && Is(tokens, j + 1, "=")) bound[j] = true;
        }
    } else if (Is(tokens, 0, "import") || Is(tokens, 0, "from")) {
        // Each name it brings, under its alias when it has one: `from 'm'
        // import enable_thinking as x` binds x, not the switch.
        for (std::size_t j = 1; j < tokens.size(); ++j) {
            if (IsAnyVariable(tokens, j) && !Is(tokens, j + 1, "as")) bound[j] = true;
        }
    }
    return bound;
}

// Whether a block tag opens (1) or closes (-1) a scope its names live in,
// or neither (0).
int ScopeStep(const std::vector<Token>& tokens) {
    for (const char* opener : {"for", "macro", "call", "with", "block", "filter"}) {
        if (Is(tokens, 0, opener)) return 1;
    }
    for (const char* closer : {"endfor", "endmacro", "endcall", "endwith", "endblock", "endfilter"}) {
        if (Is(tokens, 0, closer)) return -1;
    }
    return 0;
}

// What a template's effort is compared with: the values, appended to
// `literals`.
struct Effort {
    // reasoning_effort, and the names set to it (`set effort =
    // reasoning_effort | default('high')`), each set once and bound nowhere
    // else: a name set twice may hold something else where it is compared.
    std::set<std::string> variables;
    // The lists and dicts set once to a literal and never changed: the
    // values `in <name>` tests for (a dict's keys).
    std::map<std::string, std::vector<std::string>> named;
};

Effort EffortOf(const Names& names) {
    const auto once = [&](const std::string& name) {
        const auto it = names.bindings.find(name);
        return it != names.bindings.end() && it->second == 1 && names.mutated.count(name) == 0;
    };
    Effort effort;
    effort.variables.insert("reasoning_effort");
    // An alias of an alias is one too (set a = reasoning_effort, set b = a):
    // walked from the effort through who aliases each name, once per name --
    // re-scanning every alias until nothing grew was quadratic in a long
    // chain.
    std::map<std::string, std::vector<std::string>> aliased_by;
    for (const auto& [name, source] : names.aliases) aliased_by[source].push_back(name);
    std::vector<std::string> frontier{"reasoning_effort"};
    while (!frontier.empty()) {
        const std::string source = std::move(frontier.back());
        frontier.pop_back();
        const auto it = aliased_by.find(source);
        if (it == aliased_by.end()) continue;
        for (const auto& name : it->second) {
            if (!once(name) || !effort.variables.insert(name).second) continue;
            frontier.push_back(name);
        }
    }
    for (const auto& [name, values] : names.literals) {
        if (once(name) && effort.variables.count(name) == 0) effort.named.emplace(name, values);
    }
    return effort;
}

// A comparison of the effort with literals from `at` -- == or != one, in or
// not in a list of them or a named one -- appending them to `literals`.
void Compared(const std::vector<Token>& tokens, std::size_t at, const Effort& effort,
              std::vector<std::string>& literals) {
    for (const std::string_view op : {"==", "!="}) {
        std::vector<std::string> value;
        if (const auto end = Match(tokens, at, {op, kLiteral}, value)) {
            if (EndsOperand(tokens, *end)) literals.push_back(value.back());
            return;
        }
    }
    std::vector<std::string> none;
    std::optional<std::size_t> list = Match(tokens, at, {"in"}, none);
    if (!list) list = Match(tokens, at, {"not", "in"}, none);
    if (!list) return;
    std::size_t end = *list;
    if (const auto values = LiteralList(tokens, end)) {
        if (EndsOperand(tokens, end)) literals.insert(literals.end(), values->begin(), values->end());
        return;
    }
    // reasoning_effort in reasoning_effort_map
    if (!IsAnyVariable(tokens, *list) || !EndsOperand(tokens, *list + 1)) return;
    const auto named = effort.named.find(tokens[*list].text);
    if (named != effort.named.end()) {
        literals.insert(literals.end(), named->second.begin(), named->second.end());
    }
}

}  // namespace

TemplateFacts AnalyzeChatTemplate(std::string_view chat_template) {
    if (chat_template.size() > kMaxTemplateBytes) return {};
    struct Lexed {
        std::vector<Token> tokens;
        bool statement = false;
    };
    std::vector<Lexed> blocks;
    Names names;
    for (const CodeBlock& block : CodeBlocks(chat_template)) {
        blocks.push_back({Lex(block.code), block.statement});
        Collect(blocks.back().tokens, block.statement, names);
    }
    const Effort effort = EffortOf(names);
    const auto is_effort = [&](const std::vector<Token>& tokens, std::size_t i) {
        return IsAnyVariable(tokens, i) && effort.variables.count(tokens[i].text) != 0;
    };

    TemplateFacts facts;
    std::vector<std::string> compared;
    std::vector<std::string> defaults;
    // Where `enable_thinking` no longer names the caller's switch: each open
    // for, macro, call, with, block or filter block, true when it (or a set inside it)
    // binds the name; `thinking_set` for a set or an un-aliased import of it
    // outside them all. Jinja scopes a set to its loop or macro; an if is no
    // scope.
    std::vector<bool> scopes;
    bool thinking_set = false;
    const auto thinking_shadowed = [&] {
        return thinking_set || std::find(scopes.begin(), scopes.end(), true) != scopes.end();
    };
    for (const Lexed& block : blocks) {
        const std::vector<Token>& tokens = block.tokens;
        const std::vector<bool> bound =
            block.statement ? BindingPositions(tokens) : std::vector<bool>(tokens.size(), false);
        bool binds_thinking = false;
        for (std::size_t j = 0; j < tokens.size(); ++j) {
            if (bound[j] && tokens[j].text == "enable_thinking") binds_thinking = true;
        }
        const int step = block.statement ? ScopeStep(tokens) : 0;
        if (step < 0 && !scopes.empty()) scopes.pop_back();
        // A scope's own header reads in the enclosing scope ({% for x in
        // y if enable_thinking %}, a macro parameter's default), so the
        // reads below see the scopes as they were; the new one opens after.
        // An import names the module's members, never the caller's
        // variables: nothing in it is a read.
        const bool shadowed = thinking_shadowed() ||
                              (block.statement && (Is(tokens, 0, "import") || Is(tokens, 0, "from")));
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            // 'low' == reasoning_effort
            if (tokens[i].kind == Token::Kind::kString) {
                if ((Is(tokens, i + 1, "==") || Is(tokens, i + 1, "!=")) && is_effort(tokens, i + 2) &&
                    StartsOperand(tokens, i) && EndsOperand(tokens, i + 3)) {
                    compared.push_back(tokens[i].text);
                }
                continue;
            }
            if (tokens[i].kind != Token::Kind::kIdent) continue;
            const std::string& name = tokens[i].text;
            if (name == "reasoning_content") facts.renders_reasoning = true;
            if (name == "tool_calls") facts.renders_tool_calls = true;
            const bool assigned = i > 0 && Is(tokens, i - 1, "set") && Is(tokens, i + 1, "=");
            if (IsVariable(tokens, i, "enable_thinking") && !bound[i] && !shadowed) {
                facts.thinking_toggle = true;
            }
            if (!is_effort(tokens, i)) continue;
            // set reasoning_effort = 'medium'  (the whole statement)
            std::vector<std::string> value;
            if (assigned) {
                if (const auto end = Match(tokens, i + 1, {"=", kLiteral}, value);
                    end && *end == tokens.size()) {
                    defaults.push_back(value.back());
                }
            }
            const bool operand = StartsOperand(tokens, i);
            // reasoning_effort == 'low' (!=, in [...], not in [...] too)
            if (operand) Compared(tokens, i + 1, effort, compared);
            // reasoning_effort | default('medium'), and a comparison after it
            if (const auto end = DefaultCall(tokens, i + 1, defaults); end && operand) {
                Compared(tokens, *end, effort, compared);
            }
        }
        if (step > 0) scopes.push_back(binds_thinking);
        // A set's value was read above (set enable_thinking = enable_thinking
        // | default(true) reads the switch); from here on the name is its.
        if (binds_thinking && step == 0) {
            if (scopes.empty()) {
                thinking_set = true;
            } else {
                scopes.back() = true;
            }
        }
    }
    // A default alone names one value the template takes, not the values it
    // tells apart: no ladder without a comparison.
    if (!compared.empty()) {
        const auto named = [&](const std::string& word) {
            return std::find(compared.begin(), compared.end(), word) != compared.end() ||
                   std::find(defaults.begin(), defaults.end(), word) != defaults.end();
        };
        for (const std::string_view word : kEffortWords) {
            if (named(std::string(word))) facts.efforts.emplace_back(word);
        }
    }
    return facts;
}

std::optional<std::string> ChatTemplateOf(const json& model_info) {
    if (!model_info.is_object()) return std::nullopt;
    const auto config = model_info.find("config");
    if (config == model_info.end() || !config->is_object()) return std::nullopt;
    const auto jinja = config->find("chat_template_jinja");
    if (jinja != config->end() && jinja->is_string() && !jinja->get_ref<const std::string&>().empty()) {
        return jinja->get<std::string>();
    }
    const auto tokenizer = config->find("tokenizer_config");
    if (tokenizer == config->end() || !tokenizer->is_object()) return std::nullopt;
    const auto chat = tokenizer->find("chat_template");
    if (chat == tokenizer->end()) return std::nullopt;
    if (chat->is_string()) {
        if (chat->get_ref<const std::string&>().empty()) return std::nullopt;
        return chat->get<std::string>();
    }
    // [{"name": "default", "template": "..."}, {"name": "tool_use", ...}]:
    // the default one is what a chat renders through.
    if (!chat->is_array()) return std::nullopt;
    for (const auto& named : *chat) {
        if (!named.is_object()) continue;
        const auto name = named.find("name");
        const auto text = named.find("template");
        if (name != named.end() && name->is_string() && *name == "default" && text != named.end() &&
            text->is_string() && !text->get_ref<const std::string&>().empty()) {
            return text->get<std::string>();
        }
    }
    return std::nullopt;
}

std::optional<std::string> GgufChatTemplateOf(const json& model_info) {
    if (!model_info.is_object()) return std::nullopt;
    const auto gguf = model_info.find("gguf");
    if (gguf == model_info.end() || !gguf->is_object()) return std::nullopt;
    const auto chat = gguf->find("chat_template");
    if (chat == gguf->end() || !chat->is_string() || chat->get_ref<const std::string&>().empty()) {
        return std::nullopt;
    }
    return chat->get<std::string>();
}

}  // namespace minimal::metadata_huggingface
