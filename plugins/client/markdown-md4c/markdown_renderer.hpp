#pragma once

#include <string_view>

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/highlighter.hpp"
#include "minimal/client/sdk/render.hpp"
#include "minimal/client/sdk/theme.hpp"

namespace minimal::client::markdown_md4c {


// md4c (SAX, GFM) mapped onto ftxui::Elements by a hand-rolled adapter -- the
// same call made for openai-cpp: own the boundary rather than depend on a thin,
// unmaintained integration layer (MarkdownFTXUI was rejected for this).
//
// Render output is tested for what it must not lose (wrapping, tables,
// breaks -- tests/client_plugins_test.cpp) and pinned cell by cell for a
// corpus (tests/markdown_render_golden_test.cpp); the rest of the logic
// (span mapping, debounce) lives in SyntaxHighlighter::HighlightCode and
// StreamingMarkdownView.
class MarkdownRenderer {
public:
    // Both may be omitted: no theme -> default terminal colors, no highlighter
    // -> fenced code renders uncolored. References must outlive the renderer.
    explicit MarkdownRenderer(const Theme* theme = nullptr,
                              const CodeHighlighter* highlighter = nullptr);

    // Parses with MD_DIALECT_GITHUB (tables, strikethrough, tasklists, and the
    // permissive autolink rules chat text actually contains).
    // `options` (sdk/render.hpp): math spans off and/or paragraph-line
    // indentation kept, for a user's typed message.
    ftxui::Element Render(std::string_view markdown_text,
                          const plugins::MarkdownOptions& options = {}) const;

private:
    const Theme* theme_;
    const CodeHighlighter* highlighter_;
};

}  // namespace minimal::client::markdown_md4c
