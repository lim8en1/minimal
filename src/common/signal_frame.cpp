#include "minimal/common/signal_frame.hpp"

#include <cctype>

namespace minimal::common {

namespace {

constexpr std::string_view kSignalFrameClose = "</signal>";

// The content BODY is untrusted text placed between the wrapper's open and
// close tags. Attribute values are escaped so one meta entry cannot break out
// of its quoted attribute (see EscapeAttrValue) -- but the body sat verbatim,
// so content containing a literal "</signal>" followed by a forged
// "<signal source=\"...\">" produced a second, well-formed frame the model
// could not distinguish from a real one. Escaping every '<' removes the
// ability to open ANY tag from within the body -- the body's counterpart of
// the attribute escaping, which keeps a value inside its quotes (a '<' there
// is quoted text, not structure). '&' is escaped too, so the escaping is
// reversible: otherwise content that already spells "&lt;signal" reads
// exactly like an escaped tag.
std::string EscapeContent(const std::string& content) {
    std::string out;
    out.reserve(content.size());
    for (const char c : content) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else out += c;
    }
    return out;
}

// Attribute VALUES are escaped so one meta entry cannot break out of its
// quoted attribute and masquerade as structure: backslash and quote are
// escaped, control characters (CR/LF among them) are dropped. The VALUE text
// itself is otherwise verbatim -- a session id (uppercase ULID) or anything a
// channel sends; only the KEY is charset-filtered.
std::string EscapeAttrValue(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (std::iscntrl(static_cast<unsigned char>(c))) continue;  // control chars: dropped
        else out += c;
    }
    return out;
}

// One `"value"` at `pos` (just past the opening quote), undoing
// EscapeAttrValue; `pos` ends past the closing quote. nullopt for an
// unterminated value, or an escape or a control character the writer never
// makes.
std::optional<std::string> ReadAttrValue(std::string_view text, std::size_t& pos) {
    std::string value;
    while (pos < text.size()) {
        const char c = text[pos++];
        if (c == '"') return value;
        if (std::iscntrl(static_cast<unsigned char>(c))) return std::nullopt;
        if (c == '\\') {
            if (pos >= text.size()) return std::nullopt;
            const char escaped = text[pos++];
            if (escaped != '\\' && escaped != '"') return std::nullopt;
            value += escaped;
            continue;
        }
        value += c;
    }
    return std::nullopt;
}

// Undoes EscapeContent: `&lt;` and `&amp;` are the only entities it writes.
// A raw `<`, or an `&` that starts neither, cannot be the writer's (it
// escapes every one), so it fails the parse rather than guess.
std::optional<std::string> UnescapeContent(std::string_view body) {
    std::string out;
    out.reserve(body.size());
    for (std::size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '<') return std::nullopt;
        if (c == '&') {
            if (body.substr(i).starts_with("&amp;")) {
                out += '&';
                i += std::string_view("&amp;").size() - 1;
                continue;
            }
            if (body.substr(i).starts_with("&lt;")) {
                out += '<';
                i += std::string_view("&lt;").size() - 1;
                continue;
            }
            return std::nullopt;
        }
        out += c;
    }
    return out;
}

}  // namespace

std::string WrapSignal(const std::string& source, const std::string& signal,
                       const std::map<std::string, std::string>& attributes,
                       const std::string& content) {
    // Escaped like every other attribute below (EscapeAttrValue), not left
    // verbatim: both call sites today pre-validate source/signal against
    // IsValidSignalName's [a-z0-9._-] charset, so this is currently
    // unreachable in practice, but a caller passing an unvalidated value
    // containing '"' would otherwise break out of the attribute and forge
    // signal structure, exactly the injection class this function exists to
    // prevent for every other field.
    std::string tag = std::string(kSignalFrameOpening) + EscapeAttrValue(source) + "\"";
    // Emptiness judged after escaping: a signal of control characters alone
    // would be written signal="", which ParseSignalFrame refuses.
    if (const std::string escaped = EscapeAttrValue(signal); !escaped.empty()) {
        tag += " signal=\"" + escaped + "\"";
    }
    for (const auto& [key, value] : attributes) {
        // The same charset rule as the wire params: a key outside it is
        // silently dropped rather than rejected -- one odd attribute must not
        // cost the whole signal.
        if (!IsValidSignalName(key)) continue;
        // The frame's own attributes, emitted above: a second spelling of
        // either would let the map contradict the frame's provenance.
        if (key == "source" || key == "signal") continue;
        tag += " " + key + "=\"" + EscapeAttrValue(value) + "\"";
    }
    tag += ">";
    if (content.empty()) return tag + std::string(kSignalFrameClose);
    return tag + "\n" + EscapeContent(content) + "\n" + std::string(kSignalFrameClose);
}

std::optional<SignalFrame> ParseSignalFrame(std::string_view text) {
    if (!text.starts_with(kSignalFrameOpening)) return std::nullopt;
    std::size_t pos = kSignalFrameOpening.size();
    SignalFrame frame;
    auto source = ReadAttrValue(text, pos);
    if (!source || source->empty()) return std::nullopt;
    frame.source = std::move(*source);
    // ` key="value"` pairs up to the tag's `>`.
    while (true) {
        if (pos >= text.size()) return std::nullopt;
        if (text[pos] == '>') {
            ++pos;
            break;
        }
        if (text[pos] != ' ') return std::nullopt;
        ++pos;
        const std::size_t key_start = pos;
        while (pos < text.size() && text[pos] != '=') ++pos;
        std::string key(text.substr(key_start, pos - key_start));
        if (!IsValidSignalName(key) || !text.substr(pos).starts_with("=\"")) return std::nullopt;
        pos += 2;
        auto value = ReadAttrValue(text, pos);
        if (!value) return std::nullopt;
        if (key == "source") return std::nullopt;   // the writer never repeats it
        if (key == "signal") {
            // Only ever the first attribute, only once, and never empty (the
            // writer leaves an empty one out).
            if (value->empty() || !frame.signal.empty() || !frame.attributes.empty()) {
                return std::nullopt;
            }
            frame.signal = std::move(*value);
        } else {
            // The writer's map: each key once, ascending.
            if (!frame.attributes.empty() && key <= frame.attributes.back().first) {
                return std::nullopt;
            }
            frame.attributes.emplace_back(std::move(key), std::move(*value));
        }
    }
    const std::string_view rest = text.substr(pos);
    if (rest == kSignalFrameClose) return frame;   // an empty body
    if (!rest.starts_with('\n') || !rest.ends_with(kSignalFrameClose)) return std::nullopt;
    std::string_view body = rest.substr(1, rest.size() - 1 - kSignalFrameClose.size());
    if (!body.ends_with('\n')) return std::nullopt;
    body.remove_suffix(1);
    // An empty body is written with no newlines at all (above).
    if (body.empty()) return std::nullopt;
    auto unescaped = UnescapeContent(body);
    if (!unescaped) return std::nullopt;
    frame.body = std::move(*unescaped);
    return frame;
}

}  // namespace minimal::common
