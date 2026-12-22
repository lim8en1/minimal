#include "minimal/tools/tool_references.hpp"

namespace minimal::tools {
namespace {

bool IsReferenceChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-' || c == '.';
}

}  // namespace

std::string RewriteToolReferences(
    std::string_view text,
    const std::function<std::string(std::string_view plugin, std::string_view name)>& render) {
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t open = text.find(kToolReferenceOpen, pos);
        if (open == std::string_view::npos) break;
        const std::size_t start = open + kToolReferenceOpen.size();
        std::size_t end = start;
        while (end < text.size() && IsReferenceChar(text[end])) ++end;
        const std::string_view token = text.substr(start, end - start);
        const std::size_t dot = token.rfind('.');
        const bool well_formed = end < text.size() && text[end] == '}' && !token.empty() &&
                                 (dot == std::string_view::npos ||
                                  (dot != 0 && dot + 1 < token.size()));
        if (!well_formed) {
            // Not a reference: copy the opener and look again after it, so
            // "{tool:{tool:x}}" still finds the inner one.
            out.append(text.substr(pos, start - pos));
            pos = start;
            continue;
        }
        out.append(text.substr(pos, open - pos));
        if (dot == std::string_view::npos) {
            out += render({}, token);
        } else {
            out += render(token.substr(0, dot), token.substr(dot + 1));
        }
        pos = end + 1;
    }
    out.append(text.substr(pos));
    return out;
}

std::string PlainToolReferences(std::string_view text) {
    if (text.find(kToolReferenceOpen) == std::string_view::npos) return std::string(text);
    return RewriteToolReferences(
        text, [](std::string_view, std::string_view name) { return std::string(name); });
}

}  // namespace minimal::tools
