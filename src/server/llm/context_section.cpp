#include "minimal/llm/context_section.hpp"

#include <string_view>

namespace minimal::llm {
namespace {

constexpr std::string_view kTagName = "context-section";

std::string EscapeAttribute(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default:
                // A newline inside the quoted value would break the opening
                // tag across lines; dropped like signal frames drop them.
                // ASCII controls only: a locale's iscntrl() may claim a byte
                // of a UTF-8 character.
                // NOLINTNEXTLINE(readability-magic-numbers) -- C0 and DEL
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) break;
                out += c;
        }
    }
    return out;
}

// Whether `text` at `at` starts `context-section`, in any ASCII letter case.
// Folded by hand, not std::tolower: under a Turkish ctype locale 'I' lowers
// to a dotless i, and "</CONTEXT-SECTION>" would pass unescaped.
bool TagNameAt(std::string_view text, std::size_t at) {
    if (text.size() - at < kTagName.size()) return false;
    for (std::size_t i = 0; i < kTagName.size(); ++i) {
        char c = text[at + i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != kTagName[i]) return false;
    }
    return true;
}

}  // namespace

std::string RenderContextSection(const ContextSection& section) {
    std::string out = "<context-section";
    if (!section.title.empty()) out += " title=\"" + EscapeAttribute(section.title) + "\"";
    if (!section.source.empty()) out += " source=\"" + EscapeAttribute(section.source) + "\"";
    out += ">\n";
    // Only the frame's own tag is escaped, not markup in general: a body is
    // markdown the model reads as written, and the sequences that change its
    // meaning are the ones that would end a frame or open a fake one -- a
    // repository's AGENTS.md passing its own text off as the harness's. The
    // model reads tags case-insensitively, so the match is too.
    const std::string_view body = section.body;
    std::size_t copied = 0;
    for (std::size_t at = body.find('<'); at != std::string_view::npos;
         at = body.find('<', at + 1)) {
        const std::size_t name = at + 1 + (at + 1 < body.size() && body[at + 1] == '/' ? 1 : 0);
        if (!TagNameAt(body, name)) continue;
        out += body.substr(copied, at - copied);
        out += "&lt;";
        copied = at + 1;
    }
    out += body.substr(copied);
    if (out.back() != '\n') out += '\n';
    out += "</context-section>";
    return out;
}

}  // namespace minimal::llm
