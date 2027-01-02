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

// What the old body filled in, by token: a frozen copy of commands-md's
// renderer as it was when bodies became templates.
struct OldNames {
    std::set<std::string> names;  // args, and every declared argument and source
    std::map<std::string, std::pair<std::string, std::string>> fields;  // output:s.f -> s, f
    std::size_t required = 0;     // how many positions are always supplied
};

std::vector<std::string> ScalarNames(const YAML::Node& node) {
    std::vector<std::string> out;
    if (!node || !node.IsSequence()) return out;
    for (const auto& item : node) {
        if (item.IsScalar()) out.push_back(item.Scalar());
    }
    return out;
}

OldNames NamesOf(const YAML::Node& frontmatter) {
    OldNames out;
    out.names.insert("args");
    if (!frontmatter || !frontmatter.IsMap()) return out;
    const auto args = ScalarNames(frontmatter["args"]);
    out.required = args.size();
    out.names.insert(args.begin(), args.end());
    for (const auto& name : ScalarNames(frontmatter["optional"])) out.names.insert(name);
    const YAML::Node sources = frontmatter["sources"];
    if (!sources || !sources.IsMap()) return out;
    for (const auto& source : sources) {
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

// What `{token}` filled in, as a template expression; nullopt when the old
// body left it literal.
std::optional<Spot> Translate(const std::string& token, const OldNames& names) {
    constexpr std::string_view kJson = "|json";
    const bool json = token.size() > kJson.size() && token.ends_with(kJson);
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
            return spot;
        }
        const std::size_t index = std::stoul(name) - 1;
        const std::string path =
            (json ? "json.positional." : "positional.") + std::to_string(index);
        spot.expression = index < names.required
                              ? path
                              : "default(" + path + ", " + (json ? "\"\\\"\\\"\"" : "\"\"") + ")";
        return spot;
    }
    if (names.names.count(name) != 0) {
        spot.expression = (json ? "json." : "") + name;
        return spot;
    }
    if (const auto field = names.fields.find(name); field != names.fields.end()) {
        spot.expression = Member((json ? "json.output." : "output.") + field->second.first,
                                 field->second.second);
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

void NoteCommandBody(const std::string& text, const std::string& file, const std::string& suffix,
                     std::vector<std::string>& notes) {
    const auto parsed = config::parse_frontmatter_markdown(text);
    NoteNames(parsed.frontmatter, file, suffix, notes);
    try {
        (void)common::Template::Compile(parsed.body);
    } catch (const common::TemplateError& error) {
        // Placed in the file, as commands-md places it: the template counts
        // from the body's first line.
        std::string where = file;
        std::string message = error.what();
        if (error.line() != 0) {
            const auto head = text.size() - parsed.body.size();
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

}  // namespace minimal::startup
