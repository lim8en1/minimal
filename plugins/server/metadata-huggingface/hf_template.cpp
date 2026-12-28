#include "hf_template.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>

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
            // Printed verbatim up to {% endraw %}: text, however code-like.
            const std::size_t endraw = text.find("endraw", i);
            const std::size_t after = endraw == std::string_view::npos ? endraw : text.find("%}", endraw);
            if (after == std::string_view::npos) break;
            i = after + 2;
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

// The string literals of `[ 'a', 'b' ]` or `( 'a', 'b' )` at `i`; nullopt
// when anything but literals is listed.
std::optional<std::vector<std::string>> LiteralList(const std::vector<Token>& tokens, std::size_t i) {
    if (!Is(tokens, i, "[") && !Is(tokens, i, "(")) return std::nullopt;
    const std::string_view closer = tokens[i].text == "[" ? "]" : ")";
    std::vector<std::string> values;
    for (++i; i < tokens.size(); ++i) {
        if (Is(tokens, i, closer)) return values;
        if (tokens[i].kind != Token::Kind::kString) return std::nullopt;
        values.push_back(tokens[i].text);
        if (Is(tokens, i + 1, ",")) ++i;
    }
    return std::nullopt;
}

// A comparison of the variable with literals from `at` -- == or != one, in
// or not in a list of them -- appending them to `literals`.
void Compared(const std::vector<Token>& tokens, std::size_t at, std::vector<std::string>& literals) {
    if (Match(tokens, at, {"==", kLiteral}, literals) || Match(tokens, at, {"!=", kLiteral}, literals)) {
        return;
    }
    std::vector<std::string> none;
    std::optional<std::size_t> list = Match(tokens, at, {"in"}, none);
    if (!list) list = Match(tokens, at, {"not", "in"}, none);
    if (!list) return;
    if (const auto values = LiteralList(tokens, *list)) {
        literals.insert(literals.end(), values->begin(), values->end());
    }
}

// The variable `name` at `i`, not an attribute (message.name) of that name.
bool IsVariable(const std::vector<Token>& tokens, std::size_t i, std::string_view name) {
    return tokens[i].kind == Token::Kind::kIdent && tokens[i].text == name &&
           !(i > 0 && Is(tokens, i - 1, "."));
}

}  // namespace

TemplateFacts AnalyzeChatTemplate(std::string_view chat_template) {
    TemplateFacts facts;
    std::vector<std::string> compared;
    std::vector<std::string> defaults;
    for (const CodeBlock& block : CodeBlocks(chat_template)) {
        const std::vector<Token> tokens = Lex(block.code);
        // A loop variable or macro parameter of that name binds it; it does
        // not read the caller's switch.
        const bool binds = block.statement && !tokens.empty() &&
                           (Is(tokens, 0, "for") || Is(tokens, 0, "macro") || Is(tokens, 0, "call"));
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            // 'low' == reasoning_effort
            if (tokens[i].kind == Token::Kind::kString) {
                std::vector<std::string> none;
                if (Match(tokens, i + 1, {"==", "reasoning_effort"}, none) ||
                    Match(tokens, i + 1, {"!=", "reasoning_effort"}, none)) {
                    compared.push_back(tokens[i].text);
                }
                continue;
            }
            if (tokens[i].kind != Token::Kind::kIdent) continue;
            const std::string& name = tokens[i].text;
            if (name == "reasoning_content") facts.renders_reasoning = true;
            if (name == "tool_calls") facts.renders_tool_calls = true;
            const bool assigned = i > 0 && Is(tokens, i - 1, "set") && Is(tokens, i + 1, "=");
            if (IsVariable(tokens, i, "enable_thinking") && !assigned && !binds) {
                facts.thinking_toggle = true;
            }
            if (!IsVariable(tokens, i, "reasoning_effort")) continue;
            // set reasoning_effort = 'medium'  (the whole statement)
            std::vector<std::string> value;
            if (assigned) {
                if (const auto end = Match(tokens, i + 1, {"=", kLiteral}, value);
                    end && *end == tokens.size()) {
                    defaults.push_back(value.back());
                }
            }
            // reasoning_effort == 'low' (!=, in [...], not in [...] too)
            Compared(tokens, i + 1, compared);
            // reasoning_effort | default('medium'), and a comparison after it
            if (const auto end = Match(tokens, i + 1, {"|", "default", "(", kLiteral, ")"}, defaults)) {
                Compared(tokens, *end, compared);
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

}  // namespace minimal::metadata_huggingface
