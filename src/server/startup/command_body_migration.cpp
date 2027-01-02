#include "minimal/startup/command_body_migration.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include "minimal/common/template.hpp"
#include "minimal/config/frontmatter.hpp"

namespace minimal::startup {
namespace {

// What the old syntax filled in, by token: a frozen copy of commands-md's
// renderer as it was when bodies became templates, and of its source
// substitution as it was when sources did.
struct OldNames {
    std::set<std::string> names;  // args, and every declared argument and source it saw
    std::set<std::string> arguments;  // the declared required arguments among them
    std::set<std::string> optional;   // the declared optional arguments among them
    std::map<std::string, std::pair<std::string, std::string>> fields;  // output:s.f -> s, f
    std::size_t required = 0;     // how many positions are always supplied
    bool json = true;             // whether {x|json} was a form (a body's, no source's)
};

std::vector<std::string> ScalarNames(const YAML::Node& node) {
    std::vector<std::string> out;
    if (!node || !node.IsSequence()) return out;
    for (const auto& item : node) {
        if (item.IsScalar()) out.push_back(item.Scalar());
    }
    return out;
}

// The names a body saw (every source), or a source's `run:` entry (the
// first `sources`: the ones before it) or `sh:` script (none).
OldNames NamesOf(const YAML::Node& frontmatter,
                 std::size_t sources_seen = std::numeric_limits<std::size_t>::max()) {
    OldNames out;
    out.names.insert("args");
    if (!frontmatter || !frontmatter.IsMap()) return out;
    const auto args = ScalarNames(frontmatter["args"]);
    out.required = args.size();
    out.names.insert(args.begin(), args.end());
    out.arguments.insert(args.begin(), args.end());
    for (const auto& name : ScalarNames(frontmatter["optional"])) {
        out.names.insert(name);
        out.optional.insert(name);
    }
    const YAML::Node sources = frontmatter["sources"];
    if (!sources || !sources.IsMap()) return out;
    for (const auto& source : sources) {
        if (sources_seen-- == 0) break;
        if (!source.first.IsScalar()) continue;
        const std::string name = source.first.Scalar();
        out.names.insert(name);
        const YAML::Node output = source.second.IsMap() ? source.second["output"] : YAML::Node();
        if (!output || !output.IsMap() || !output["type"] || !output["type"].IsScalar() ||
            output["type"].Scalar() != "json") {
            continue;
        }
        for (const auto& field : ScalarNames(output["fields"])) {
            out.fields.emplace("output:" + name + "." + field, std::make_pair(name, field));
        }
    }
    return out;
}

bool AllDigits(std::string_view token) {
    return !token.empty() &&
           std::all_of(token.begin(), token.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// The old renderer's token end: the next brace, when it is a '}'.
std::size_t TokenClose(const std::string& text, std::size_t open) {
    const auto next = text.find_first_of("{}", open + 1);
    return next != std::string::npos && text[next] == '}' ? next : std::string::npos;
}

// One placeholder the old body filled in: where it sits, and the template
// expression that renders the same.
struct Spot {
    std::size_t at = 0;
    std::size_t size = 0;
    std::string expression;  // empty: it rendered nothing
    bool literal = false;    // `expression` is text to write as is, not a tag
    std::string optional;    // the optional argument it named, if one
    // It could fill in nothing where an argument was typed for every
    // required one: a position past those, {args} with none required, a
    // source's output or field. (An optional counts apart.)
    bool may_be_empty = false;
};

// A name a template reads as one: a letter or '_', then letters, digits, '_'
// and '-' (commands-md's own rule).
bool TemplateName(std::string_view name) {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
    };
    return !name.empty() &&
           (std::isalpha(static_cast<unsigned char>(name.front())) != 0 || name.front() == '_') &&
           std::all_of(name.begin(), name.end(), word);
}

// `base` stepped into `key`: a dotted path when the key reads as one.
std::string Member(const std::string& base, const std::string& key) {
    const bool plain = !key.empty() && std::all_of(key.begin(), key.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
    });
    if (plain) return base + "." + key;
    return "at(" + base + ", " + nlohmann::json(key).dump() + ")";
}

bool IsArgument(const std::string& name, const OldNames& names) {
    return names.arguments.count(name) != 0;
}

// What `{token}` filled in, as a template expression; nullopt when the old
// body left it literal.
std::optional<Spot> Translate(const std::string& token, const OldNames& names) {
    constexpr std::string_view kJson = "|json";
    const bool json = names.json && token.size() > kJson.size() && token.ends_with(kJson);
    const std::string name = json ? token.substr(0, token.size() - kJson.size()) : token;
    Spot spot;
    if (AllDigits(name)) {
        // A position: 1-based there, 0-based in the list. Only a canonical
        // number ever matched a typed argument; any other all-digit token
        // ({0}, {01}, more digits than any count of arguments) rendered empty.
        const bool canonical = name.front() != '0' &&
                               name.size() <= std::numeric_limits<unsigned>::digits10;
        if (!canonical) {
            if (json) {
                spot.expression = "\"\"";
                spot.literal = true;
            }
            spot.may_be_empty = !json;
            return spot;
        }
        const std::size_t index = std::stoul(name) - 1;
        spot.may_be_empty = index >= names.required;
        const std::string path =
            (json ? "json.positional." : "positional.") + std::to_string(index);
        spot.expression = index < names.required
                              ? path
                              : "default(" + path + ", " + (json ? "\"\\\"\\\"\"" : "\"\"") + ")";
        return spot;
    }
    if (names.names.count(name) != 0) {
        spot.expression = (json ? "json." : "") + name;
        if (names.optional.count(name) != 0) {
            spot.optional = name;
        } else {
            // What is neither an argument nor `args` (with one required)
            // is a source.
            spot.may_be_empty = name == "args" ? names.required == 0
                                               : !IsArgument(name, names);
        }
        return spot;
    }
    if (const auto field = names.fields.find(name); field != names.fields.end()) {
        spot.expression = Member((json ? "json.output." : "output.") + field->second.first,
                                 field->second.second);
        spot.may_be_empty = true;
        return spot;
    }
    return std::nullopt;
}

// The old renderer's walk: each placeholder it filled in, in order.
std::vector<Spot> OldPlaceholders(const std::string& body, const OldNames& names) {
    std::vector<Spot> spots;
    for (std::size_t i = body.find('{'); i != std::string::npos; i = body.find('{', i)) {
        const auto close = TokenClose(body, i);
        if (close == std::string::npos) {
            ++i;
            continue;
        }
        auto spot = Translate(body.substr(i + 1, close - i - 1), names);
        if (!spot) {
            // Literal: only its '{', and the scan resumes at the next
            // character, as the old renderer did.
            ++i;
            continue;
        }
        spot->at = i;
        spot->size = close + 1 - i;
        spots.push_back(std::move(*spot));
        i = close + 1;
    }
    return spots;
}

// Where `close` ends the tag whose body starts at `from`: past a quoted
// string (a template's "..." or '...', backslash escapes in it), as the
// template reads it -- `{{ "}}" }}` is one tag. A comment holds no strings.
std::size_t TagEnd(const std::string& body, std::size_t from, std::string_view close,
                   bool strings) {
    for (std::size_t i = from; i < body.size(); ++i) {
        if (body.compare(i, close.size(), close) == 0) return i;
        if (!strings || (body[i] != '"' && body[i] != '\'')) continue;
        const char quote = body[i];
        for (++i; i < body.size() && body[i] != quote; ++i) {
            if (body[i] == '\\') ++i;
        }
    }
    return std::string::npos;
}

// Where `body`'s template tags are, as [begin, end) spans: what a body
// written as a template already holds.
std::vector<std::pair<std::size_t, std::size_t>> TagSpans(const std::string& body) {
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    for (std::size_t i = body.find('{'); i != std::string::npos && i + 1 < body.size();
         i = body.find('{', i)) {
        const char kind = body[i + 1];
        const std::string_view close = kind == '{' ? "}}" : kind == '%' ? "%}" : kind == '#' ? "#}" : "";
        if (close.empty()) {
            ++i;
            continue;
        }
        const auto end = TagEnd(body, i + 2, close, kind != '#');
        if (end == std::string::npos) break;
        spans.emplace_back(i, end + close.size());
        i = end + close.size();
    }
    return spans;
}

// Whether a '{' followed by `next` opens a tag.
bool OpensTag(char next) { return next == '{' || next == '%' || next == '#'; }

// `text` written as literal template text: each '{' that would open a tag
// with what follows it -- in the text, or the tag written next to it
// (`tag_follows`) -- as {{ "{" }}. So is one opening what the old syntax
// would fill in (`{1}`, left when a `{0}` between its pieces rendered
// nothing): a second run must not take the text for a placeholder.
std::string Literal(const std::string& text, bool tag_follows, const OldNames& names) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool last = i + 1 == text.size();
        const auto placeholder = [&] {
            const auto close = TokenClose(text, i);
            return close != std::string::npos &&
                   Translate(text.substr(i + 1, close - i - 1), names).has_value();
        };
        if (text[i] == '{' && ((last ? tag_follows : OpensTag(text[i + 1])) || placeholder())) {
            out += "{{ \"{\" }}";
        } else {
            out += text[i];
        }
    }
    return out;
}

// The words and names commands-md reserves (commands_md_parse.cpp
// kReservedNames).
constexpr std::array<std::string_view, 11> kReservedNames = {
    "args", "positional", "output", "json", "true", "false", "null", "and", "or", "in", "not"};

void NoteNames(const YAML::Node& frontmatter, const std::string& file, const std::string& suffix,
               std::vector<std::string>& notes) {
    if (!frontmatter || !frontmatter.IsMap()) return;
    std::vector<std::string> declared = ScalarNames(frontmatter["args"]);
    for (auto& name : ScalarNames(frontmatter["optional"])) declared.push_back(std::move(name));
    if (const YAML::Node sources = frontmatter["sources"]; sources && sources.IsMap()) {
        for (const auto& source : sources) {
            if (source.first.IsScalar()) declared.push_back(source.first.Scalar());
        }
    }
    for (const auto& name : declared) {
        if (std::find(kReservedNames.begin(), kReservedNames.end(), name) != kReservedNames.end()) {
            notes.push_back(file + ": the name '" + name + "' is reserved in a command now, and "
                            "the command does not load; rename it, in its frontmatter and body" +
                            suffix);
        } else if (!TemplateName(name)) {
            notes.push_back(file + ": the name '" + name + "' cannot be read by a template (a "
                            "letter or '_', then letters, digits, '_' and '-'), and the command "
                            "does not load; rename it, in its frontmatter and body" + suffix);
        }
    }
}


// --- sources: `run:` entries and `sh:` scripts ----------------------------------

// `text` as a template's literal text: its tags and pieces, in order, each
// text run's '{' escaped against what really follows it (Literal).
// `wrapped`: a tag follows the last piece.
std::string Pieces(const std::vector<std::pair<bool, std::string>>& pieces, bool wrapped,
                   const OldNames& names) {
    std::string out;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        const auto& [tag, piece] = pieces[i];
        out += tag ? piece : Literal(piece, i + 1 < pieces.size() || wrapped, names);
    }
    return out;
}

// One `run:` entry, rewritten as the template that renders the argument it
// passed. An entry naming an optional argument was left out when one was
// not given: now it is left out when it renders nothing, so it renders
// nothing then -- an entry of that optional alone already does. `empties`:
// the old entry could pass an empty argument, which is left out now.
std::string RewriteEntry(const std::string& entry, const OldNames& names, bool& empties) {
    const std::vector<Spot> spots = OldPlaceholders(entry, names);
    std::vector<std::pair<bool, std::string>> pieces;
    const auto text_piece = [&pieces](std::string_view piece) {
        if (piece.empty()) return;
        if (pieces.empty() || pieces.back().first) pieces.emplace_back(false, "");
        pieces.back().second += piece;
    };
    std::vector<std::string> optional;
    bool may_be_empty = true;  // every placeholder in it could fill in nothing
    std::size_t at = 0;
    for (const auto& spot : spots) {
        text_piece(std::string_view(entry).substr(at, spot.at - at));
        if (spot.literal || spot.expression.empty()) {
            text_piece(spot.expression);
        } else {
            pieces.emplace_back(true, "{{ " + spot.expression + " }}");
        }
        if (!spot.optional.empty() &&
            std::find(optional.begin(), optional.end(), spot.optional) == optional.end()) {
            optional.push_back(spot.optional);
        }
        may_be_empty = may_be_empty && spot.may_be_empty;
        at = spot.at + spot.size;
    }
    text_piece(std::string_view(entry).substr(at));
    const bool text = std::any_of(pieces.begin(), pieces.end(),
                                  [](const auto& piece) { return !piece.first; });
    empties = !text && optional.empty() && may_be_empty;
    const bool alone = optional.size() == 1 && pieces.size() == 1 && spots.size() == 1;
    if (optional.empty() || alone) return Pieces(pieces, false, names);
    std::string test;
    for (const auto& name : optional) {
        test += (test.empty() ? "" : " and ") + name + " != \"\"";
    }
    return "{% if " + test + " %}" + Pieces(pieces, true, names) + "{% endif %}";
}

bool Compiles(const std::string& text) {
    try {
        (void)common::Template::Compile(text);
        return true;
    } catch (const common::TemplateError&) {
        return false;
    }
}

// Whether `entry` is in the old syntax, judged as a body is: a placeholder
// it filled in, outside any template tag or in an entry that does not
// compile. What makes a file's sources old: one that does not compile and
// holds none is as likely a template's typo as old literal text.
bool OldEntry(const std::string& entry, const OldNames& names) {
    const auto spots = OldPlaceholders(entry, names);
    if (spots.empty()) return false;
    if (!Compiles(entry)) return true;
    const auto spans = TagSpans(entry);
    return std::any_of(spots.begin(), spots.end(), [&](const Spot& spot) {
        return std::none_of(spans.begin(), spans.end(), [&](const auto& span) {
            return span.first <= spot.at && spot.at + spot.size <= span.second;
        });
    });
}

// Whether `entry`, in a file whose sources are in the old syntax, was
// written as a template already (a source rewritten by hand), and keeps its
// tags: it compiles, holds an expression or a statement, and nothing the
// old syntax filled in, even inside a tag. Anything else there is old text
// -- `{{a}}` passed {A}, a `{# c #}` or `{{.Name}}` itself.
bool WrittenAsTemplate(const std::string& entry, const OldNames& names) {
    if (!OldPlaceholders(entry, names).empty() || !Compiles(entry)) return false;
    const auto spans = TagSpans(entry);
    return std::any_of(spans.begin(), spans.end(),
                       [&](const auto& span) { return entry[span.first + 1] != '#'; });
}

// Where a placeholder sits in a `sh:` script, as far as quoting goes.
enum class ShellQuoting { kNone, kSingle, kDouble };

// Separates words and operators: what may precede `#` for it to start a
// comment, and what ends a heredoc delimiter word.
bool IsShellBreak(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '(' ||
           c == ')' || c == '<' || c == '>';
}

// A `sh:` script as the old plugin's scan read it: its text, and each
// placeholder it filled in with the quoting context it sat in.
struct ScriptPiece {
    std::string text;
    std::size_t value = 0;  // 1 + the index into ScannedScript::values; 0: text
    ShellQuoting quoting = ShellQuoting::kNone;
};
struct ScannedScript {
    std::vector<ScriptPiece> pieces;
    std::vector<Spot> values;              // each distinct placeholder, first use first
    std::vector<std::string> tokens;       // each one's text, "{name}"
    std::vector<std::string> unexpanded;   // a placeholder in a quoted heredoc body
};

// A frozen copy of the old plugin's `sh:` scan (SubstituteScript), which
// decided the form of each placeholder's shell variable reference: '...',
// "..." and backslash escapes; comments (left alone); heredocs (an unquoted
// body read as if double-quoted; a quoted one expands nothing, so a
// placeholder there was an error); `$(...)`/`...` command substitutions,
// each a fresh quoting context, and `$((...))`, read as if double-quoted.
// What it returns is where each placeholder sat instead of the reference.
ScannedScript ScanScript(const std::string& script, const OldNames& names) {
    ScannedScript result;
    const auto emit = [&result](std::string_view text) {
        if (text.empty()) return;
        if (result.pieces.empty() || result.pieces.back().value != 0) result.pieces.emplace_back();
        result.pieces.back().text += text;
    };
    std::map<std::string, std::size_t> number_of;  // token -> 1 + its index in values
    // The value a known placeholder at `at` fills in, and where it ends.
    const auto placeholder = [&](std::size_t at, std::size_t& close) -> std::optional<std::size_t> {
        if (script[at] != '{') return std::nullopt;
        close = TokenClose(script, at);
        if (close == std::string::npos) return std::nullopt;
        const std::string token = script.substr(at + 1, close - at - 1);
        auto spot = Translate(token, names);
        if (!spot) return std::nullopt;
        const auto [number, added] = number_of.emplace(token, result.values.size() + 1);
        if (added) {
            result.values.push_back(std::move(*spot));
            result.tokens.push_back("{" + token + "}");
        }
        return number->second;
    };
    const auto reference = [&result](std::size_t value, ShellQuoting quoting) {
        result.pieces.push_back({"", value, quoting});
    };

    struct Heredoc {
        std::string delimiter;
        bool quoted = false;
        bool strip_tabs = false;
    };
    std::vector<Heredoc> pending;
    enum class Nest { kTop, kParen, kBacktick, kArith };
    struct Context {
        Nest nest = Nest::kTop;
        ShellQuoting quoting = ShellQuoting::kNone;
        int parens = 0;
        bool body = false;
    };
    const auto step = [&](std::vector<Context>& stack, std::size_t at,
                          std::size_t limit) -> std::size_t {
        Context& context = stack.back();
        ShellQuoting& quoting = context.quoting;
        const bool arith = context.nest == Nest::kArith;
        const char c = script[at];
        if (c == '\\' && quoting != ShellQuoting::kSingle && at + 1 < limit) {
            emit(std::string_view(script).substr(at, 2));
            return at + 2;
        }
        if (quoting != ShellQuoting::kSingle) {
            std::size_t opened = 0;
            Nest nest = Nest::kParen;
            if (script.compare(at, 3, "$((") == 0) {
                opened = 3;
                nest = Nest::kArith;
            } else if (script.compare(at, 2, "$(") == 0) {
                opened = 2;
            } else if (c == '`' && context.nest != Nest::kBacktick) {
                opened = 1;
                nest = Nest::kBacktick;
            }
            if (opened != 0) {
                emit(std::string_view(script).substr(at, opened));
                stack.push_back({nest, ShellQuoting::kNone, 0, false});
                return at + opened;
            }
            std::size_t closed = 0;
            if (c == '`' && context.nest == Nest::kBacktick) {
                closed = 1;
            } else if (quoting == ShellQuoting::kNone && c == '(' && context.nest != Nest::kTop) {
                ++context.parens;
            } else if (quoting == ShellQuoting::kNone && c == ')' && context.parens > 0) {
                --context.parens;
            } else if (quoting == ShellQuoting::kNone && c == ')' && context.nest == Nest::kParen) {
                closed = 1;
            } else if (arith && script.compare(at, 2, "))") == 0) {
                closed = 2;
            }
            if (closed != 0) {
                emit(std::string_view(script).substr(at, closed));
                stack.pop_back();
                return at + closed;
            }
        }
        std::size_t close = 0;
        const bool quotes = !arith && !context.body;
        if (c == '\'' && quoting != ShellQuoting::kDouble && quotes) {
            quoting = quoting == ShellQuoting::kSingle ? ShellQuoting::kNone : ShellQuoting::kSingle;
        } else if (c == '"' && quoting != ShellQuoting::kSingle && quotes) {
            quoting = quoting == ShellQuoting::kDouble ? ShellQuoting::kNone : ShellQuoting::kDouble;
        } else if (const auto n = placeholder(at, close); n && close < limit) {
            reference(*n, arith ? ShellQuoting::kDouble : quoting);
            return close + 1;
        }
        emit(std::string_view(&script[at], 1));
        return at + 1;
    };
    std::vector<Context> contexts(1);
    std::size_t i = 0;
    while (i < script.size()) {
        const char c = script[i];
        std::size_t close = 0;
        const Context& context = contexts.back();
        if (context.quoting == ShellQuoting::kNone && context.nest != Nest::kArith) {
            if (c == '#' && (i == 0 || IsShellBreak(script[i - 1]))) {
                const std::size_t end = std::min(script.find('\n', i), script.size());
                emit(std::string_view(script).substr(i, end - i));
                i = end;
                continue;
            }
            if (script.compare(i, 2, "<<") == 0 && script.compare(i, 3, "<<<") != 0) {
                Heredoc doc;
                emit("<<");
                i += 2;
                if (i < script.size() && script[i] == '-') {
                    doc.strip_tabs = true;
                    emit(std::string_view(&script[i++], 1));
                }
                while (i < script.size() && (script[i] == ' ' || script[i] == '\t')) {
                    emit(std::string_view(&script[i++], 1));
                }
                while (i < script.size() && !IsShellBreak(script[i])) {
                    const char w = script[i];
                    if (w == '\'' || w == '"') {
                        doc.quoted = true;
                        const std::size_t end = std::min(script.find(w, i + 1), script.size());
                        doc.delimiter.append(script, i + 1, end - i - 1);
                        const std::size_t stop = std::min(end + 1, script.size());
                        emit(std::string_view(script).substr(i, stop - i));
                        i = stop;
                        continue;
                    }
                    if (w == '\\') {
                        doc.quoted = true;
                        emit(std::string_view(&script[i++], 1));
                        if (i < script.size()) {
                            doc.delimiter += script[i];
                            emit(std::string_view(&script[i++], 1));
                        }
                        continue;
                    }
                    doc.delimiter += w;
                    emit(std::string_view(&script[i++], 1));
                }
                pending.push_back(std::move(doc));
                continue;
            }
            if (c == '\n' && !pending.empty()) {
                emit(std::string_view(&script[i++], 1));
                for (const Heredoc& doc : pending) {
                    std::vector<Context> body(1, Context{Nest::kTop, ShellQuoting::kDouble, 0,
                                                         /*body=*/true});
                    bool ended = false;
                    while (i < script.size() && !ended) {
                        const std::size_t nl = script.find('\n', i);
                        const std::size_t end = nl == std::string::npos ? script.size() : nl;
                        std::string_view line(script.data() + i, end - i);
                        std::string_view bare = line;
                        if (doc.strip_tabs) {
                            while (!bare.empty() && bare.front() == '\t') bare.remove_prefix(1);
                        }
                        ended = bare == doc.delimiter;
                        for (std::size_t at = i; at < end;) {
                            if (ended) {
                                emit(std::string_view(&script[at++], 1));
                            } else if (!doc.quoted) {
                                const Context& inner = body.back();
                                if (script[at] == '#' && !inner.body &&
                                    inner.quoting == ShellQuoting::kNone &&
                                    inner.nest != Nest::kArith && IsShellBreak(script[at - 1])) {
                                    emit(std::string_view(script).substr(at, end - at));
                                    at = end;
                                } else {
                                    at = step(body, at, end);
                                }
                            } else if (script[at] == '{' &&
                                       (close = TokenClose(script, at)) < end &&
                                       Translate(script.substr(at + 1, close - at - 1), names)) {
                                // The old scan refused the script here, at
                                // every invocation: its text now.
                                result.unexpanded.push_back(script.substr(at, close + 1 - at));
                                emit(std::string_view(script).substr(at, close + 1 - at));
                                at = close + 1;
                            } else {
                                emit(std::string_view(&script[at++], 1));
                            }
                        }
                        if (nl != std::string::npos) emit("\n");
                        i = nl == std::string::npos ? script.size() : nl + 1;
                    }
                }
                pending.clear();
                continue;
            }
        }
        i = step(contexts, i, script.size());
    }
    return result;
}

// Whether `script` reads or sets its own positional parameters -- $1.., $@,
// $*, $#, $0, shift, set --, getopts -- which hold different values now.
// A coarse scan: a false alarm costs a note.
bool UsesPositionals(const std::string& script) {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
    };
    for (std::size_t i = 0; i + 1 < script.size(); ++i) {
        if (script[i] != '$') continue;
        const bool braced = script[i + 1] == '{';
        const std::size_t at = braced ? i + 2 : i + 1;
        if (at >= script.size()) break;
        const char c = script[at];
        // ${#name} is a length, not the count (${#1} reads $1).
        if (c == '#' && braced && at + 1 < script.size() && word(script[at + 1]) &&
            std::isdigit(static_cast<unsigned char>(script[at + 1])) == 0) {
            continue;
        }
        if ((c >= '0' && c <= '9') || c == '@' || c == '*' || c == '#') return true;
    }
    for (const std::string_view name : {"shift", "getopts", "set --"}) {
        for (auto at = script.find(name); at != std::string::npos;
             at = script.find(name, at + 1)) {
            const std::size_t after = at + name.size();
            if ((at == 0 || !word(script[at - 1])) &&
                (after >= script.size() || !word(script[after]))) {
                return true;
            }
        }
    }
    return false;
}

// What a `sh:` source becomes: /bin/sh -c over the script, each placeholder
// in it a "$N" reference written for where it sits, and the values as the
// entries after "--" ($0). Those that always fill in something are $1..
// first, so a value that may be empty -- left out now, moving those after
// it -- moves only the others that may be.
std::vector<std::string> ScriptArgv(const std::string& script, const OldNames& script_names,
                                    const OldNames& entry_names, const std::string& where,
                                    std::vector<std::string>& notes) {
    const ScannedScript scanned = ScanScript(script, script_names);
    std::vector<std::size_t> number(scanned.values.size(), 0);  // its $N; 0: always empty
    std::vector<std::string> values;
    std::vector<std::string> maybe;  // the ones that may be empty, by their old token
    std::vector<std::string> optional;
    for (const bool later : {false, true}) {
        for (std::size_t v = 0; v < scanned.values.size(); ++v) {
            const Spot& spot = scanned.values[v];
            if (spot.expression.empty()) continue;  // an all-digit token no argument matches
            const bool may_be_empty = spot.may_be_empty || !spot.optional.empty();
            if (may_be_empty != later) continue;
            values.push_back("{{ " + spot.expression + " }}");
            number[v] = values.size();
            if (later) maybe.push_back(scanned.tokens[v]);
            if (!spot.optional.empty()) optional.push_back(spot.optional);
        }
    }
    std::string text;
    for (const auto& piece : scanned.pieces) {
        if (piece.value == 0) {
            text += piece.text;
            continue;
        }
        const std::size_t n = number[piece.value - 1];
        if (n == 0) {
            // Nothing, as one word where the word was the placeholder alone.
            if (piece.quoting == ShellQuoting::kNone) text += "\"\"";
            continue;
        }
        const std::string ref = n < 10 ? "$" + std::to_string(n) : "${" + std::to_string(n) + "}";
        switch (piece.quoting) {
            case ShellQuoting::kNone: text += "\"" + ref + "\""; break;
            case ShellQuoting::kDouble: text += ref; break;
            case ShellQuoting::kSingle: text += "'\"" + ref + "\"'"; break;
        }
    }

    for (const auto& token : scanned.unexpanded) {
        notes.push_back(where + ": " + token + " in a quoted heredoc body (<<'...') refused the "
                        "script at every run; it is now the text " + token);
    }
    for (const auto& name : optional) {
        notes.push_back(where + ": with the optional argument '" + name + "' not given it ran "
                        "nothing; now the script runs, that value empty");
    }
    if (maybe.size() > 1) {
        std::string list;
        for (const auto& name : maybe) list += (list.empty() ? "" : ", ") + name;
        notes.push_back(where + ": an empty value among " + list + " is now left out of its "
                        "command line, and the ones after it move down a parameter; give each "
                        "a value that is never empty, or branch in the script");
    }
    if (UsesPositionals(script)) {
        notes.push_back(where + ": the script reads or sets its own positional parameters ($1.., "
                        "$@, $#, shift, set --), which now hold the values after \"--\" in the "
                        "order written there; check it");
    }
    // An empty script ran nothing; an empty entry is left out now, and sh
    // -c with no script fails, so it is the no-op.
    std::vector<std::string> argv = {"/bin/sh", "-c",
                                     text.empty() ? ":" : Literal(text, false, entry_names)};
    if (!values.empty()) {
        argv.push_back("--");
        argv.insert(argv.end(), values.begin(), values.end());
    }
    return argv;
}

// --- sources: the frontmatter's text, edited -----------------------------------

// One replacement in the frontmatter's YAML text.
struct Edit {
    std::size_t at = 0;
    std::size_t size = 0;
    std::string text;
};

// Where the scalar whose text starts at `at` ends: past a quoted one's
// closing quote, else at its line's end, a comment, a key's ": " or (in a
// flow collection) a ',', ']' or '}', trailing blanks left out. npos for
// what this does not follow (a block scalar): the caller checks the edit
// anyway.
std::size_t ScalarEnd(std::string_view yaml, std::size_t at, bool flow, bool key) {
    if (at >= yaml.size()) return std::string_view::npos;
    const char first = yaml[at];
    if (first == '"') {
        for (std::size_t i = at + 1; i < yaml.size(); ++i) {
            if (yaml[i] == '\\') {
                ++i;
            } else if (yaml[i] == '"') {
                return i + 1;
            }
        }
        return std::string_view::npos;
    }
    if (first == '\'') {
        for (std::size_t i = at + 1; i < yaml.size(); ++i) {
            if (yaml[i] != '\'') continue;
            if (i + 1 < yaml.size() && yaml[i + 1] == '\'') {
                ++i;
                continue;
            }
            return i + 1;
        }
        return std::string_view::npos;
    }
    if (first == '|' || first == '>') return std::string_view::npos;
    const auto key_end = [&](std::size_t i) {
        return key && yaml[i] == ':' &&
               (i + 1 >= yaml.size() || yaml[i + 1] == ' ' || yaml[i + 1] == '\t' ||
                yaml[i + 1] == '\n');
    };
    std::size_t end = at;
    while (end < yaml.size() && yaml[end] != '\n' && !key_end(end) &&
           !(flow && (yaml[end] == ',' || yaml[end] == ']' || yaml[end] == '}')) &&
           !(yaml[end] == '#' && end > at && (yaml[end - 1] == ' ' || yaml[end - 1] == '\t'))) {
        ++end;
    }
    while (end > at && (yaml[end - 1] == ' ' || yaml[end - 1] == '\t')) --end;
    return end;
}

// A scalar's span as an edit's target; false when it cannot be placed.
bool SpanOf(const YAML::Node& node, std::string_view yaml, bool flow, bool key, Edit& edit) {
    const YAML::Mark mark = node.Mark();
    if (mark.is_null() || mark.pos < 0) return false;
    edit.at = static_cast<std::size_t>(mark.pos);
    const std::size_t end = ScalarEnd(yaml, edit.at, flow, key);
    if (end == std::string_view::npos) return false;
    edit.size = end - edit.at;
    return true;
}

// A string as YAML writes it in double quotes: JSON's escapes are YAML's.
std::string Quoted(const std::string& text) { return nlohmann::json(text).dump(); }

std::string FlowList(const std::vector<std::string>& items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) out += (i == 0 ? "" : ", ") + Quoted(items[i]);
    return out + "]";
}

// Whether two YAML trees say the same: scalars by text, maps in order.
bool SameTree(const YAML::Node& a, const YAML::Node& b) {
    if (a.Type() != b.Type()) return false;
    if (a.IsScalar()) return a.Scalar() == b.Scalar();
    if (a.IsSequence()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (!SameTree(a[i], b[i])) return false;
        }
        return true;
    }
    if (a.IsMap()) {
        if (a.size() != b.size()) return false;
        auto left = a.begin();
        auto right = b.begin();
        for (; left != a.end(); ++left, ++right) {
            if (!SameTree(left->first, right->first) || !SameTree(left->second, right->second)) {
                return false;
            }
        }
        return true;
    }
    return true;
}

// A note when `body` does not compile, placed in `text`'s file.
void NoteBody(const std::string& text, const std::string& body, const std::string& file,
              const std::string& suffix, std::vector<std::string>& notes) {
    try {
        (void)common::Template::Compile(body);
    } catch (const common::TemplateError& error) {
        // Placed in the file, as commands-md places it: the template counts
        // from the body's first line.
        std::string where = file;
        std::string message = error.what();
        if (error.line() != 0) {
            const auto head = text.size() - body.size();
            const auto line =
                error.line() + static_cast<std::size_t>(std::count(
                                   text.begin(), text.begin() + static_cast<std::ptrdiff_t>(head),
                                   '\n'));
            const std::string own =
                std::to_string(error.line()) + ":" + std::to_string(error.column()) + ": ";
            if (message.starts_with(own)) message.erase(0, own.size());
            where += ":" + std::to_string(line) + ":" + std::to_string(error.column());
        }
        notes.push_back(where + ": its body does not compile as a template (" + message +
                        "), and the command does not load; fix it by hand" + suffix);
    }
}

}  // namespace

std::optional<std::string> TemplateCommandBody(const std::string& text, const std::string& file) {
    config::ParsedFrontmatter parsed;
    try {
        parsed = config::parse_frontmatter_markdown(text);
    } catch (const std::exception& error) {
        throw std::runtime_error(file + ": its frontmatter does not parse (" + error.what() + ")");
    }
    const std::string& body = parsed.body;
    const OldNames names = NamesOf(parsed.frontmatter);
    const std::vector<Spot> spots = OldPlaceholders(body, names);

    std::optional<std::string> compile_error;
    try {
        (void)common::Template::Compile(body);
    } catch (const common::TemplateError& error) {
        compile_error = error.what();
    }
    // A template already when it compiles and every old-looking placeholder
    // sits inside one of its tags.
    const auto spans = TagSpans(body);
    const bool outside = std::any_of(spots.begin(), spots.end(), [&](const Spot& spot) {
        return compile_error || std::none_of(spans.begin(), spans.end(), [&](const auto& span) {
                   return span.first <= spot.at && spot.at + spot.size <= span.second;
               });
    });
    if (!outside) return std::nullopt;

    // The body as literal text and tags, in order: text runs merged (a spot
    // that rendered nothing joins the text on either side of it), so each
    // run's '{' is escaped against what really follows it.
    std::vector<std::pair<bool, std::string>> pieces;  // is a tag, its text
    const auto text_piece = [&pieces](std::string_view piece) {
        if (piece.empty()) return;
        if (pieces.empty() || pieces.back().first) pieces.emplace_back(false, "");
        pieces.back().second += piece;
    };
    std::size_t at = 0;
    for (const auto& spot : spots) {
        text_piece(std::string_view(body).substr(at, spot.at - at));
        if (spot.literal || spot.expression.empty()) {
            text_piece(spot.expression);
        } else {
            pieces.emplace_back(true, "{{ " + spot.expression + " }}");
        }
        at = spot.at + spot.size;
    }
    text_piece(std::string_view(body).substr(at));
    std::string out;
    out.reserve(body.size());
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        const auto& [tag, piece] = pieces[i];
        out += tag ? piece : Literal(piece, i + 1 < pieces.size(), names);
    }
    // A body of placeholders that all rendered nothing stays a body (its
    // empty prompt an error, as before), not the no-body mode a blank one is.
    const auto blank = [](const std::string& text) {
        return text.find_first_not_of(" \t\r\n") == std::string::npos;
    };
    if (blank(out) && !blank(body)) out = "{{ \"\" }}" + out;
    // What it wrote must load: a rewrite that does not compile is this
    // step's mistake, reported, never written.
    try {
        (void)common::Template::Compile(out);
    } catch (const common::TemplateError& error) {
        throw std::runtime_error(file + ": the body rewritten as a template does not compile (" +
                                 error.what() + ")");
    }
    return text.substr(0, text.size() - body.size()) + out;
}

std::optional<std::string> TemplateCommandSources(const std::string& text, const std::string& file,
                                                  const std::string& original_at,
                                                  std::vector<std::string>& notes) {
    config::ParsedFrontmatter parsed;
    try {
        parsed = config::parse_frontmatter_markdown(text);
    } catch (const std::exception& error) {
        throw std::runtime_error(file + ": its frontmatter does not parse (" + error.what() + ")");
    }
    const YAML::Node& frontmatter = parsed.frontmatter;
    if (!frontmatter || !frontmatter.IsMap()) return std::nullopt;
    const YAML::Node sources = frontmatter["sources"];
    if (!sources || !sources.IsMap()) return std::nullopt;

    // What the old plugin substituted: a `run:` entry saw the arguments and
    // the sources before it, a `sh:` script the arguments alone, neither
    // the {x|json} form.
    const auto names_at = [&frontmatter](std::size_t seen) {
        OldNames names = NamesOf(frontmatter, seen);
        names.json = false;
        return names;
    };
    const OldNames script_names = names_at(0);
    // The old syntax when a source is a `sh:` script, or an entry holds
    // what it filled in or does not compile; else the sources are in
    // today's, and left alone (a second run).
    bool old = false;
    std::size_t index = 0;
    for (const auto& source : sources) {
        const YAML::Node& map = source.second;
        const OldNames names = names_at(index++);
        if (!map.IsMap()) continue;
        if (map["sh"]) old = true;
        const YAML::Node run = map["run"];
        if (!run || !run.IsSequence()) continue;
        for (const auto& item : run) {
            if (item.IsScalar() && OldEntry(item.Scalar(), names)) old = true;
        }
    }
    if (!old) return std::nullopt;

    const std::size_t yaml_start = text.find('\n') + 1;
    const std::string_view yaml = std::string_view(text).substr(yaml_start);
    YAML::Node expected = YAML::Clone(frontmatter);
    std::vector<Edit> edits;
    bool placed = true;
    std::vector<std::string> own_notes;
    index = 0;
    for (const auto& source : sources) {
        const YAML::Node& map = source.second;
        const OldNames names = names_at(index++);
        if (!source.first.IsScalar() || !map.IsMap()) continue;
        const std::string name = source.first.Scalar();
        const std::string where = file + ": source '" + name + "'";
        const bool flow = map.Style() == YAML::EmitterStyle::Flow;
        const YAML::Node sh = map["sh"];
        const YAML::Node run = map["run"];
        std::optional<std::vector<std::string>> argv;
        if (sh && !run) {
            // Neither form alone loaded before; left to its author.
            if (!sh.IsScalar()) continue;
            argv = ScriptArgv(sh.Scalar(), script_names, names, where, own_notes);
            for (const auto& entry : map) {
                if (!entry.first.IsScalar() || entry.first.Scalar() != "sh") continue;
                Edit key;
                if (!SpanOf(entry.first, yaml, flow, /*key=*/true, key)) placed = false;
                key.text = "run";
                edits.push_back(std::move(key));
            }
            Edit value;
            if (!SpanOf(sh, yaml, flow, /*key=*/false, value)) placed = false;
            value.text = FlowList(*argv);
            edits.push_back(std::move(value));
        } else if (run && !sh && run.IsSequence()) {
            // A list with an entry that is not one value never loaded: left
            // to its author.
            if (!std::all_of(run.begin(), run.end(),
                             [](const YAML::Node& item) { return item.IsScalar(); })) {
                continue;
            }
            std::vector<std::string> entries;
            bool changed = false;
            const bool flow_list = run.Style() == YAML::EmitterStyle::Flow;
            std::size_t number = 0;
            std::string empties;  // the entries that could pass an empty argument
            for (const auto& item : run) {
                ++number;
                if (WrittenAsTemplate(item.Scalar(), names)) {
                    // Either reading is a guess: said, so a wrong one is
                    // found before the command runs.
                    own_notes.push_back(where + ": run entry " + std::to_string(number) + " (" +
                                        Quoted(item.Scalar()) + ") is taken as written as a "
                                        "template already, and kept; the syntax before "
                                        "templates passed it as its text");
                    entries.push_back(item.Scalar());
                    continue;
                }
                bool empty = false;
                std::string rewritten = RewriteEntry(item.Scalar(), names, empty);
                if (empty) {
                    empties += (empties.empty() ? "" : ", ") + std::to_string(number) + " (" +
                               Quoted(item.Scalar()) + ")";
                }
                if (rewritten != item.Scalar()) {
                    changed = true;
                    Edit edit;
                    if (!SpanOf(item, yaml, flow_list, /*key=*/false, edit)) placed = false;
                    edit.text = Quoted(rewritten);
                    edits.push_back(std::move(edit));
                }
                entries.push_back(std::move(rewritten));
            }
            if (!empties.empty()) {
                own_notes.push_back(where + ": run entry " + empties + " passed an empty "
                                    "argument where it filled in nothing; now such an entry is "
                                    "left out");
            }
            if (changed) argv = std::move(entries);
        }
        if (!argv) continue;
        // What it must load as: run: where sh: or run: was, in its place.
        std::size_t number = 0;
        for (const auto& entry : *argv) {
            ++number;
            try {
                (void)common::Template::Compile(entry);
            } catch (const common::TemplateError& error) {
                throw std::runtime_error(where + ": run entry " + std::to_string(number) +
                                         " rewritten as a template does not compile (" +
                                         error.what() + ")");
            }
        }
        YAML::Node list(YAML::NodeType::Sequence);
        for (const auto& entry : *argv) list.push_back(entry);
        YAML::Node rebuilt(YAML::NodeType::Map);
        for (const auto& entry : map) {
            const bool argv_key = entry.first.IsScalar() &&
                                  (entry.first.Scalar() == "sh" || entry.first.Scalar() == "run");
            if (argv_key) {
                rebuilt.force_insert(YAML::Node("run"), list);
            } else {
                rebuilt.force_insert(YAML::Clone(entry.first), YAML::Clone(entry.second));
            }
        }
        expected["sources"][name] = rebuilt;
    }
    if (edits.empty()) return std::nullopt;
    notes.insert(notes.end(), own_notes.begin(), own_notes.end());

    // In the text, so the rest of the frontmatter -- comments, layout --
    // stays as written; where the edit does not read back as intended (a
    // scalar the span scan does not follow), the frontmatter written out.
    if (placed) {
        std::sort(edits.begin(), edits.end(),
                  [](const Edit& a, const Edit& b) { return a.at > b.at; });
        std::string edited = text;
        for (const auto& edit : edits) edited.replace(yaml_start + edit.at, edit.size, edit.text);
        try {
            const auto reread = config::parse_frontmatter_markdown(edited);
            if (reread.body == parsed.body && SameTree(reread.frontmatter, expected)) {
                return edited;
            }
        } catch (const std::exception&) {
            // Written out below.
        }
    }
    YAML::Emitter emitter;
    emitter << expected;
    const std::string head = text.substr(0, text.size() - parsed.body.size());
    if (head.find("\n#") != std::string::npos || head.find(" #") != std::string::npos ||
        head.find("\t#") != std::string::npos) {
        notes.push_back(file + ": its frontmatter comments were not carried over (see " +
                        original_at + ")");
    }
    return "---\n" + std::string(emitter.c_str()) + "\n---\n" + parsed.body;
}

void NoteCommandFile(const std::string& text, const std::string& file, const std::string& suffix,
                     std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    NoteNames(parsed.frontmatter, file, suffix, notes);
    const YAML::Node& frontmatter = parsed.frontmatter;
    const YAML::Node sources =
        frontmatter && frontmatter.IsMap() ? frontmatter["sources"] : YAML::Node();
    for (const auto& source : sources && sources.IsMap() ? sources : YAML::Node()) {
        const YAML::Node& map = source.second;
        const YAML::Node run = map.IsMap() ? map["run"] : YAML::Node();
        if (!run || !run.IsSequence()) continue;
        std::size_t number = 0;
        for (const auto& item : run) {
            ++number;
            if (!item.IsScalar()) continue;
            try {
                (void)common::Template::Compile(item.Scalar());
            } catch (const common::TemplateError& error) {
                // Placed where the entry starts: the frontmatter is the
                // file's from its second line.
                const YAML::Mark mark = item.Mark();
                std::string where = file;
                if (!mark.is_null()) {
                    const std::size_t at = text.find('\n') + 1 + static_cast<std::size_t>(mark.pos);
                    const bool quoted = at < text.size() && (text[at] == '"' || text[at] == '\'');
                    where += ":" + std::to_string(mark.line + 2) + ":" +
                             std::to_string(mark.column + (quoted ? 2 : 1));
                }
                const std::string name =
                    source.first.IsScalar() ? source.first.Scalar() : YAML::Dump(source.first);
                notes.push_back(where + ": source '" + name + "' run entry " +
                                std::to_string(number) + " does not compile as a template (at " +
                                error.what() + " in the entry), and the command does not load; "
                                "fix it by hand" + suffix);
            }
        }
    }
    NoteBody(text, parsed.body, file, suffix, notes);
}

}  // namespace minimal::startup
