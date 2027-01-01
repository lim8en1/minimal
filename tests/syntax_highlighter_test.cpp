#include "minimal/client/render/syntax_highlighter.hpp"
#include "syntax_grammars.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

namespace minimal::client {

namespace {

// The bundled grammar set, as the host assembles it from the registry.
const std::vector<LanguageDefinition>& Bundled() {
    static const auto kLanguages = syntax_grammars::Definitions();
    return kLanguages;
}

Theme TestTheme() {
    return Theme::Parse(R"({"name": "test", "colors": {}})", ColorDepth::Truecolor);
}

// Renders Highlight()'s Elements to text, the same "ToText" pattern
// client_plugins_test.cpp uses: asserts CONTENT, not visual layout.
std::string ToText(const ftxui::Elements& lines) {
    std::string out;
    for (const auto& line : lines) {
        ftxui::Screen screen(200, 1);
        ftxui::Render(screen, line);
        std::string row = screen.ToString();
        while (!row.empty() && (row.back() == ' ' || row.back() == '\r')) row.pop_back();
        out += row;
        out += '\n';
    }
    return out;
}

// Applies the span list with the same rule the renderer documents -- Plain is
// a default, not a claim; among categorized spans the later (deeper) node wins
// -- yielding (category, text) pieces. What the tests assert on: the mapping
// from node types to categories, not the FTXUI output.
std::vector<std::pair<HighlightCategory, std::string>> Resolve(
    std::string_view code, const std::vector<HighlightSpan>& spans) {
    std::vector<std::pair<HighlightCategory, std::string>> pieces;
    uint32_t pos = 0;
    for (const HighlightSpan& span : spans) {
        if (span.category == HighlightCategory::Plain) continue;
        const uint32_t begin = std::max(span.start_byte, pos);
        if (begin < span.end_byte) {
            pieces.emplace_back(span.category,
                                std::string(code.substr(begin, span.end_byte - begin)));
        }
        pos = std::max(pos, span.end_byte);
    }
    return pieces;
}

bool HasPiece(const std::vector<std::pair<HighlightCategory, std::string>>& pieces,
              HighlightCategory category, std::string_view text) {
    for (const auto& [c, t] : pieces) {
        if (c == category && t == text) return true;
    }
    return false;
}

}  // namespace

TEST_CASE("C++ keywords, strings, comments and types are categorized") {
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const std::string code = "int main() {\n  // returns nothing\n  return 0;\n}\n";
    const auto pieces = Resolve(code, highlighter.HighlightCode(code, "cpp"));
    CHECK(HasPiece(pieces, HighlightCategory::Type, "int"));
    CHECK(HasPiece(pieces, HighlightCategory::Keyword, "return"));
    CHECK(HasPiece(pieces, HighlightCategory::Comment, "// returns nothing"));
    CHECK(HasPiece(pieces, HighlightCategory::Number, "0"));
}

TEST_CASE("Aliases resolve to the vendored grammars") {
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const std::string code = "def f():\n    return 1\n";
    const auto pieces = Resolve(code, highlighter.HighlightCode(code, "py"));
    CHECK(HasPiece(pieces, HighlightCategory::Keyword, "def"));
    CHECK(highlighter.Supports("c++"));
    CHECK(highlighter.Supports("sh"));
    CHECK(!highlighter.Supports("cobol"));
}

// The bug: the fence text is lowercased before comparing, but a plugin's
// registered key (LanguageDefinition::name) never was -- a mixed-case
// registration like "HCL" was unreachable by any fence spelling at all,
// including its own exact case.
TEST_CASE("A plugin-registered grammar key resolves case-insensitively") {
    const auto& vendored = Bundled();
    REQUIRE_FALSE(vendored.empty());
    const std::vector<LanguageDefinition> languages = {
        LanguageDefinition{"HCL", vendored[0].language_fn, vendored[0].rules},
    };
    const SyntaxHighlighter highlighter(TestTheme(), languages);
    CHECK(highlighter.Supports("hcl"));
    CHECK(highlighter.Supports("HCL"));
    CHECK(highlighter.Supports("Hcl"));
}

TEST_CASE("An unsupported language is one Plain span over the whole input") {
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const std::string code = "some [unusual] source\n";
    const auto spans = highlighter.HighlightCode(code, "cobol");
    REQUIRE(spans.size() == 1);
    CHECK(spans[0].category == HighlightCategory::Plain);
    CHECK(spans[0].start_byte == 0);
    CHECK(spans[0].end_byte == code.size());
}

TEST_CASE("Every vendored language categorizes its comment") {
    // Guards the table drift failure mode: a grammar update renames node types
    // silently (unlisted -> Plain), and the curated set is only worth shipping
    // if the basics still land.
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const struct {
        const char* language;
        const char* code;
        const char* comment_text;
    } kCases[] = {
        {"cpp", "// hi\n", "// hi"},
        {"python", "# hi\n", "# hi"},
        {"javascript", "// hi\n", "// hi"},
        {"typescript", "// hi\n", "// hi"},
        {"bash", "# hi\n", "# hi"},
        {"rust", "// hi\n", "// hi"},
        {"go", "// hi\n", "// hi"},
    };
    for (const auto& test_case : kCases) {
        INFO(test_case.language);
        const auto pieces =
            Resolve(test_case.code, highlighter.HighlightCode(test_case.code, test_case.language));
        CHECK(HasPiece(pieces, HighlightCategory::Comment, test_case.comment_text));
    }
}

// B2: Highlight() memoizes its result on (language, code) -- a completed code
// block is byte-identical between a streaming message's 120 ms debounce
// ticks, so re-running the tree-sitter traversal AND rebuilding every
// ftxui::text Element for it was pure waste. This checks the cache SERVES
// THE RIGHT CONTENT, not merely that it's fast: two different snippets in the
// same language must not collide, and re-highlighting the FIRST one after the
// SECOND (a cache hit past the most-recent entry) must still return its own
// text, not the second's.
TEST_CASE("Incremental parse never reuses a stale tree from an unrelated block") {
    // The bug: Collect() fed tree-sitter WHATEVER tree it last produced for
    // this language as the incremental base, without ts_tree_edit() -- which
    // tree-sitter's own contract requires, and without it silently reuses old
    // nodes by byte position against text that never produced them. Two
    // back-to-back, UNRELATED code blocks for the same language (two chat
    // messages, or two fenced blocks in one reply) shared one parser_cache_
    // slot, so the second reused the first's parse.
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const std::string block_a = "import os\n";
    highlighter.HighlightCode(block_a, "python");   // seeds parser_cache_'s tree for "python"

    // NOT an extension of block_a: a different block entirely. "# setup"
    // must be its own Comment, never block_a's import_statement node reused
    // at byte 0.
    const std::string block_b = "# setup\n";
    const auto pieces = Resolve(block_b, highlighter.HighlightCode(block_b, "python"));
    CHECK(HasPiece(pieces, HighlightCategory::Comment, "# setup"));
}

TEST_CASE("Incremental parse correctly categorizes content appended after the cached base") {
    // The companion to the test above: a genuine streaming-growth append
    // (this call's code is the previous call's code with a suffix appended,
    // the debounce-tick shape a still-growing block actually produces) DOES
    // take the incremental-reuse path (ts_tree_edit + the previous tree), and
    // the appended suffix must still parse correctly.
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    highlighter.HighlightCode("def f():\n", "python");
    const std::string grown = "def f():\n    return 1\n";
    const auto pieces = Resolve(grown, highlighter.HighlightCode(grown, "python"));
    CHECK(HasPiece(pieces, HighlightCategory::Keyword, "return"));
    CHECK(HasPiece(pieces, HighlightCategory::Number, "1"));
}

TEST_CASE("Incremental parse keeps a deeper node's colour inside a node the append extended") {
    // The cached prefix spans went in ahead of the walk's, so an ancestor
    // straddling the unchanged prefix (a string the append extended) landed
    // AFTER its cached descendants, and the reverse paint let the ancestor
    // win: the expansion inside turned to String. Painted, the incremental
    // answer must be the full parse's.
    const auto painted = [](std::string_view code, const std::vector<HighlightSpan>& spans) {
        std::vector<std::tuple<HighlightCategory, uint32_t, uint32_t>> out;
        for (const auto& span : ApplySpanOverrides(code, spans)) {
            out.emplace_back(span.category, span.start_byte, span.end_byte);
        }
        return out;
    };
    const std::string base = "echo \"a $((1+2)) b\n";
    const std::string grown = base + "c\"\n";
    const SyntaxHighlighter incremental(TestTheme(), Bundled());
    incremental.HighlightCode(base, "bash");
    const auto streamed = incremental.HighlightCode(grown, "bash");
    const SyntaxHighlighter fresh(TestTheme(), Bundled());
    CHECK(painted(grown, streamed) == painted(grown, fresh.HighlightCode(grown, "bash")));
}

TEST_CASE("HighlightCode's incremental spans do not reuse Highlight's for the same block") {
    // The two share the block's cache key; Highlight's cached spans lack the
    // Plain ones, so a reused prefix lost them from HighlightCode's answer.
    // A named theme: the highlighter keeps a reference, and Highlight reads it.
    const auto theme = TestTheme();
    const SyntaxHighlighter mixed(theme, Bundled());
    mixed.Highlight("def f():\n", "python", 7);
    const std::string grown = "def f():\n    return 1\n";
    const auto spans = mixed.HighlightCode(grown, "python", 7);
    const SyntaxHighlighter fresh(TestTheme(), Bundled());
    const auto expected = fresh.HighlightCode(grown, "python", 7);
    REQUIRE(spans.size() == expected.size());
    for (std::size_t i = 0; i < spans.size(); ++i) {
        CAPTURE(i);
        CHECK(spans[i].category == expected[i].category);
        CHECK(spans[i].start_byte == expected[i].start_byte);
        CHECK(spans[i].end_byte == expected[i].end_byte);
    }
}

TEST_CASE("Highlight caches by (language, code) without cross-contaminating entries") {
    // A NAMED local, not TestTheme() inline: SyntaxHighlighter stores
    // `const Theme&`, and a reference member initialized from a temporary
    // constructor ARGUMENT is not lifetime-extended by that -- only a
    // reference bound directly to a temporary is. `HighlightCode()` (every
    // other test in this file) never touches theme_, so that dangling
    // reference stayed latent; Highlight() does (color_of/ColorFor), and
    // this is the first test in the file to call it.
    const Theme theme = TestTheme();
    const SyntaxHighlighter highlighter(theme, Bundled());
    const std::string code_a = "int a() { return 1; }\n";
    const std::string code_b = "int b() { return 2; }\n";

    const std::string first_a = ToText(highlighter.Highlight(code_a, "cpp"));
    CHECK(first_a.find("return 1") != std::string::npos);

    const std::string first_b = ToText(highlighter.Highlight(code_b, "cpp"));
    CHECK(first_b.find("return 2") != std::string::npos);
    CHECK(first_b != first_a);

    // A repeat of `code_a` -- now the SECOND-most-recent cache entry -- must
    // still resolve to its own content, not `code_b`'s.
    const std::string second_a = ToText(highlighter.Highlight(code_a, "cpp"));
    CHECK(second_a == first_a);

    // Same code, different language key: must not collide on `code` alone.
    const std::string as_python = ToText(highlighter.Highlight(code_a, "python"));
    CHECK_FALSE(as_python.empty());
}

// The bug: the cache's exact-match lookup always misses for a growing
// streaming block (each debounce tick's code differs from the last), so
// every tick pushed a brand-new entry instead of recognizing "this is the
// same block, just longer" -- retaining one near-duplicate prefix entry per
// tick (full code copy + materialized Elements) until kHighlightCacheCap
// ticks later evicted it.
TEST_CASE("Highlight collapses a growing streaming block into one cache entry, "
         "not one per tick") {
    const Theme theme = TestTheme();
    const SyntaxHighlighter highlighter(theme, Bundled());

    std::string code = "def f():\n";
    highlighter.Highlight(code, "python");
    CHECK(highlighter.CacheSizeForTesting() == 1);

    // Ten more debounce ticks, each appending to the SAME block.
    for (int i = 0; i < 10; ++i) {
        code += "    x = " + std::to_string(i) + "\n";
        highlighter.Highlight(code, "python");
    }
    CHECK(highlighter.CacheSizeForTesting() == 1);   // still one entry, not eleven

    // An unrelated block for the same language is its own, separate entry.
    highlighter.Highlight("import os\n", "python");
    CHECK(highlighter.CacheSizeForTesting() == 2);
}

TEST_CASE("Highlight hands each caller nodes of its own, cached or not") {
    // The cache returned the same Element nodes to every caller: two
    // identical blocks in one frame shared them, and a node is laid out
    // where its last parent put it -- one block blank, the other drawn twice.
    const Theme theme = TestTheme();
    const SyntaxHighlighter highlighter(theme, Bundled());
    const auto first = highlighter.Highlight("int x = 1;\n", "cpp");
    const auto second = highlighter.Highlight("int x = 1;\n", "cpp");
    REQUIRE(highlighter.CacheSizeForTesting() == 1);   // the second was a hit
    REQUIRE(first.size() == second.size());
    REQUIRE_FALSE(first.empty());
    CHECK(first.front().get() != second.front().get());
    CHECK(ToText(first) == ToText(second));
}

TEST_CASE("the incremental parser keeps a bounded number of block trees") {
    // One tree and a full source copy per (language, fence ordinal), never
    // evicted: a document with many fences kept every one for the run.
    const Theme theme = TestTheme();
    const SyntaxHighlighter highlighter(theme, Bundled());
    for (std::size_t block = 1; block <= minimal::client::kHighlightTreeCacheCap * 3; ++block) {
        highlighter.HighlightCode("x = " + std::to_string(block) + "\n", "python", block);
    }
    CHECK(highlighter.TreeSlotsForTesting() == minimal::client::kHighlightTreeCacheCap);
    // An evicted block still highlights (a full parse).
    const auto spans = highlighter.HighlightCode("x = 1\n", "python", 1);
    CHECK_FALSE(spans.empty());
}

// The /theme swap path replaces the referenced Theme's CONTENTS in place and
// calls OnThemeChanged(); highlight_cache_ bakes the old colors into its
// cached Elements, so without the clear, every cached block would keep the
// previous theme's palette. First cell's foreground is a robust proxy: "int"
// is a Keyword span, colored when the theme supplies syntax_keyword.
TEST_CASE("OnThemeChanged drops color-baked cache entries after a theme swap") {
    const auto fg_at = [](const ftxui::Elements& lines) -> std::optional<ftxui::Color> {
        ftxui::Screen screen(80, 1);
        ftxui::Render(screen, lines.at(0));
        return screen.PixelAt(0, 0).foreground_color;
    };

    Theme swapped = Theme::Parse(R"({"name": "a", "colors": {"syntax_keyword": "#ff0000"}})",
                                 ColorDepth::Truecolor);
    SyntaxHighlighter highlighter(swapped, Bundled());
    // "return" is a Keyword node in the vendored C++ grammar ("int" would be
    // a Type, a different role); the theme below supplies only
    // syntax_keyword, so an uncategorized cell would read as Default here --
    // which is the failure mode this assertion exists to catch.
    const std::string code = "return a;\n";

    const auto before = fg_at(highlighter.Highlight(code, "cpp"));
    REQUIRE(before.has_value());
    CHECK(*before == ftxui::Color(255, 0, 0));

    // The swap itself: same object (the reference the highlighter holds stays
    // valid), new contents. Until OnThemeChanged runs, the cache must still
    // serve the OLD color -- that is exactly what the clear fixes.
    swapped = Theme::Parse(R"({"name": "b", "colors": {"syntax_keyword": "#00ff00"}})",
                           ColorDepth::Truecolor);
    const auto stale = fg_at(highlighter.Highlight(code, "cpp"));
    REQUIRE(stale.has_value());
    CHECK(*stale == ftxui::Color(255, 0, 0));

    highlighter.OnThemeChanged();
    const auto fresh = fg_at(highlighter.Highlight(code, "cpp"));
    REQUIRE(fresh.has_value());
    CHECK(*fresh == ftxui::Color(0, 255, 0));
}

}  // namespace minimal::client

namespace minimal::client {

// The bug: the TUI builds its highlighter from the grammar registry, and that
// path never applied a language's function-name positions -- only the old
// built-in table did -- so `foo` in `foo()` was never colored as a function
// in the real app, only in tests.
TEST_CASE("function names highlight through the registry's table, as the TUI builds it",
          "[syntax_highlighter][regression]") {
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const std::string code = "def greet():\n    pass\n";
    const auto spans = highlighter.HighlightCode(code, "python");
    const bool named = std::any_of(spans.begin(), spans.end(), [&](const HighlightSpan& span) {
        return span.category == HighlightCategory::Function &&
               code.substr(span.start_byte, span.end_byte - span.start_byte) == "greet";
    });
    CHECK(named);
    // And the aliases come from the grammars too.
    CHECK(highlighter.CanonicalLanguageFor("py") == "python");
    CHECK(highlighter.CanonicalLanguageFor("YML") == "yaml");
    CHECK(highlighter.CanonicalLanguageFor("cobol").empty());
    // A label the grammar cannot parse is not an alias: it renders plain.
    CHECK(highlighter.CanonicalLanguageFor("tsx").empty());
    CHECK(highlighter.CanonicalLanguageFor("json5").empty());
}

TEST_CASE("a highlighted line wider than its box wraps behind a marker instead of losing its tail",
          "[syntax_highlighter][wrap]") {
    // Each highlighted line used to be an hbox of text() runs: wider than the
    // terminal, its tail (here the closing brace) was clipped with nothing on
    // screen to say so.
    const Theme theme = TestTheme();
    const SyntaxHighlighter highlighter(theme, Bundled());
    const std::string code = "int sum() { return first_value + second_value + third_value; }";
    const ftxui::Elements lines = highlighter.Highlight(code, "cpp");
    REQUIRE(lines.size() == 1);

    // Indented like a markdown code block: the indent stays, the line wraps.
    ftxui::Screen screen(30, 5);
    ftxui::Render(screen, ftxui::vbox({ftxui::hbox({ftxui::text("  "), lines[0]})}));
    const std::string frame = screen.ToString();
    CHECK(frame.find("  int sum() {") != std::string::npos);
    CHECK(frame.find("  " + std::string(kWrapMarker)) != std::string::npos);
    CHECK(frame.find("}") != std::string::npos);
    // Nothing dropped: the screen's characters, markers and indents aside,
    // spell the whole line.
    std::string drawn;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 2; x < screen.dimx(); ++x) drawn += screen.CellAt(x, y).character;
    }
    std::string squeezed;
    for (std::size_t at = 0; at < drawn.size();) {
        if (drawn.compare(at, kWrapMarker.size(), kWrapMarker) == 0) {
            at += kWrapMarker.size();
            continue;
        }
        if (drawn[at] != ' ') squeezed += drawn[at];
        ++at;
    }
    std::string expected;
    for (const char c : code) {
        if (c != ' ') expected += c;
    }
    CHECK(squeezed == expected);
}

TEST_CASE("a wrapped line that fits takes one row and draws no marker", "[syntax_highlighter][wrap]") {
    const ftxui::Element line = WrappedLine({{"short", ftxui::Color::Default}}, ftxui::Color::Default);
    ftxui::Screen screen(30, 3);
    ftxui::Render(screen, ftxui::vbox({line, ftxui::text("next")}));
    const std::string frame = screen.ToString();
    CHECK(frame.find("short") != std::string::npos);
    CHECK(frame.find(std::string(kWrapMarker)) == std::string::npos);
    CHECK(minimal::testing::ScreenLineOf(frame, "next") == 1);
}

TEST_CASE("The grammar tables name the node types the grammars emit", "[syntax]") {
    // Each was a rule for a node type the grammar does not have, or a node
    // type with no rule: it drew Plain.
    const SyntaxHighlighter highlighter(TestTheme(), Bundled());
    const struct {
        const char* language;
        const char* code;
        HighlightCategory category;
        const char* text;
    } kCases[] = {
        {"cpp", "class A {};\n", HighlightCategory::Keyword, "class"},
        {"cpp", "using T = int;\n", HighlightCategory::Keyword, "using"},
        {"rust", "let mut x = 1;\n", HighlightCategory::Keyword, "mut"},
        {"bash", "greet() { echo hi; }\n", HighlightCategory::Function, "greet"},
        {"bash", "local x=1\n", HighlightCategory::Keyword, "local"},
        {"typescript", "declare function foo(): void;\n", HighlightCategory::Function, "foo"},
    };
    for (const auto& test_case : kCases) {
        INFO(test_case.language << ": " << test_case.code);
        const auto pieces =
            Resolve(test_case.code, highlighter.HighlightCode(test_case.code, test_case.language));
        CHECK(HasPiece(pieces, test_case.category, test_case.text));
    }
}

}  // namespace minimal::client

namespace minimal::client {

TEST_CASE("WrappedLine: a tab goes to its stop, and a control character reaches no cell",
          "[syntax_highlighter][wrapped_line]") {
    // Text not expanded first lost its tabs (Utf8ToGlyphs drops them), and
    // its indentation with them. Controls are FTXUI's to drop, and it does:
    // no ESC or C1 CSI reaches a cell.
    const ftxui::Elements lines = {
        WrappedLine({{"a\tb", ftxui::Color::Default}, {"\x1b[2Jc\x07\xC2\x9B", ftxui::Color::Default}},
                    ftxui::Color::Default)};
    const std::string drawn = ToText(lines);
    INFO(drawn);
    CHECK(drawn == "a   b[2Jc\n");
    CHECK(drawn.find('\x1b') == std::string::npos);
    CHECK(drawn.find('\t') == std::string::npos);
    CHECK(drawn.find("\xC2\x9B") == std::string::npos);   // a C1 CSI
}

}  // namespace minimal::client

namespace minimal::client {

namespace {

// Every cell of `element` drawn `width` cells wide: each row's characters,
// then its foreground colors -- '.' for none, else a letter per distinct
// color in first-seen order. A wide glyph's placeholder cell reads '_'.
std::string DrawnCells(const ftxui::Element& element, int width, int height) {
    ftxui::Screen screen(width, height);
    ftxui::Render(screen, element);
    std::vector<ftxui::Color> seen;
    std::string out;
    for (int y = 0; y < height; ++y) {
        std::string chars;
        std::string colors;
        for (int x = 0; x < width; ++x) {
            const auto& cell = screen.PixelAt(x, y);
            if (cell.character.empty()) {
                chars += '_';
            } else {
                chars += cell.character;
            }
            if (cell.foreground_color == ftxui::Color::Default) {
                colors += '.';
                continue;
            }
            auto it = std::find(seen.begin(), seen.end(), cell.foreground_color);
            if (it == seen.end()) it = seen.insert(seen.end(), cell.foreground_color);
            colors += static_cast<char>('a' + (it - seen.begin()));
        }
        out += chars;
        out += '|';
        out += colors;
        out += '\n';
    }
    return out;
}

}  // namespace

TEST_CASE("WrappedLine: every cell it draws, at widths that wrap and that do not",
          "[syntax_highlighter][wrapped_line]") {
    // Pinned cell for cell -- characters, wide-glyph placeholders, colors,
    // the marker -- so a change to how the line is stored cannot change what
    // it draws.
    const ftxui::Color red = ftxui::Color::RGB(200, 0, 0);
    const ftxui::Color blue = ftxui::Color::RGB(0, 0, 200);
    const ftxui::Color marker = ftxui::Color::RGB(90, 90, 90);
    const struct {
        std::vector<TextRun> runs;
        int width;
        int height;
        const char* expected;
    } kCases[] = {
        {{{"int value = ", red}, {"compute(alpha, beta);", blue}}, 40, 2,
             "int value = compute(alpha, beta);_______|aaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbb.......\n"
             "________________________________________|........................................\n"},
        {{{"int value = ", red}, {"compute(alpha, beta);", blue}}, 10, 5,
             "int value |aaaaaaaaaa\n"
             "↪ = comput|bbaacccccc\n"
             "↪ e(alpha,|bbcccccccc\n"
             "↪  beta);_|bbccccccc.\n"
             "__________|..........\n"},
        {{{"int value = ", red}, {"compute(alpha, beta);", ftxui::Color::Default}}, 7, 6,
             "int val|aaaaaaa\n"
             "↪ ue = |bbaaaaa\n"
             "↪ compu|bb.....\n"
             "↪ te(al|bb.....\n"
             "↪ pha, |bb.....\n"
             "↪ beta)|bb.....\n"},
        {{{"abcdef", red}}, 3, 2,
             "abc|aaa\n"
             "___|...\n"},
        {{{"ab", red}, {"日本語のテキスト", blue}, {"z", ftxui::Color::Default}}, 9, 4,
             "ab日_本_語__|aab.b.b..\n"
             "↪ の_テ_キ__|ccb.b.b..\n"
             "↪ ス_ト_z__|ccb.b....\n"
             "_________|.........\n"},
        {{{"\tx\ty", red}, {"z\t", blue}, {"w", ftxui::Color::Default}}, 6, 4,
             "    x |aaaaaa\n"
             "↪   yz|bbaaac\n"
             "↪   w_|bbcc..\n"
             "______|......\n"},
        {{{"e\xCC\x81x\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBDy", red}, {"", blue}, {"tail", blue}}, 5, 4,
             "éx👍🏽y|aaaaa\n"
             "↪ tai|bbccc\n"
             "↪ l__|bbc..\n"
             "_____|.....\n"},
        {{}, 5, 1,
             "_____|.....\n"},
    };
    for (const auto& test_case : kCases) {
        const std::string drawn = DrawnCells(WrappedLine(test_case.runs, marker), test_case.width,
                                             test_case.height);
        INFO("width " << test_case.width << "\n" << drawn);
        CHECK(drawn == test_case.expected);
    }
}

}  // namespace minimal::client
