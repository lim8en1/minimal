// The md4c engine's rendered markdown, cell by cell, against a checked-in file
// (tests/data/markdown_render/golden.txt): every cell's character, colours
// and attributes for a corpus of documents at widths 20, 40, 80 and 120, and
// under an ftxui selection. Inline text is laid out by the engine's own
// wrapping node, which reproduces ftxui's flexbox of one element per word;
// this pins that it draws exactly what the flexbox drew -- word wrapping,
// punctuation glued to its word, inline styles, long words breaking, wide
// characters, tables stacked or in a grid, selection highlighting.
//
// A failure means the drawing changed. If the change is deliberate,
// regenerate the file and review the diff before committing it:
//
//   MINIMAL_UPDATE_GOLDEN=1 build/tests/minimal_tests "[markdown_golden]"
//   git diff tests/data/markdown_render/

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/dom/selection.hpp>
#include <ftxui/screen/screen.hpp>

#include "markdown_renderer.hpp"
#include "minimal/client/sdk/theme.hpp"

using namespace minimal::client;

namespace {

std::filesystem::path GoldenPath() {
    return std::filesystem::path(MINIMAL_TESTS_DATA_DIR) / "markdown_render" / "golden.txt";
}

struct Doc {
    const char* name;
    const char* markdown;
    bool keep_indent = false;
};

// One document per case the inline layout must keep: each is drawn at every
// width below, and beside a gutter at one of them.
const Doc kDocs[] = {
    {"prose",
     "The quick brown fox jumps over the lazy dog, then keeps running across the field "
     "until the sun sets behind the hills and the evening grows quiet and cold."},
    {"styles",
     "Plain **bold words here** and *italic words here* and `inline code span` and "
     "~~struck through words~~ and ***both at once*** end."},
    {"links",
     "See [the docs](https://example.com/docs) or [https://example.com](https://example.com) "
     "and <https://example.org/a>. Also ![alt text](img/pic.png) and [x](y)."},
    {"glue",
     "Call `foo()`, then **bar**. Wrap (`x`) and \"**quoted**\"; AT&amp;T &mdash; "
     "a**b**c d*e*f `g`h; end `code`.\n\nxxxxxxxxx `yy`, zz xxxxxxxxx **yy**. zz"},
    {"softbreaks",
     "first source line\nsecond source line \nthird after trailing space\nfourth"},
    {"hardbreaks", "line one  \nline two\\\nline three with more words"},
    {"long_words",
     "A url https://example.com/a/very/long/path/that/keeps/going/and/going/index.html "
     "and a path /usr/local/share/minimal/plugins.d/markdown-md4c.json in prose, "
     "base64 QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVphYmNkZWZnaGlqa2xtbm9wcXJzdHV2d3h5eg== end."},
    {"long_glued",
     "Use `averyveryverylongidentifier_name_that_runs_on`, then see "
     "<https://example.com/some/rather/long/path/to/a/page.html>. Also "
     "**aaaaaaaaaaaaaaa**bbbbbbbbbbbbbbb and **cccccccccccccccccccccccc**dd."},
    {"boundary_words",
     "nineteen_columns_xx twenty_columns_xxxx twentyone_columns_xxx short words after"},
    {"wide",
     "日本語のテキスト と 中文 混合 text with 한국어 words, emoji 👍🏽 and e\xCC\x81 here. "
     "日本語のテキストが長く続く行で空白がない場合はどうなるのでしょうか終わり"},
    {"headings",
     "# A top heading with several words that wrap\n\n### small heading `code`\n\nbody text"},
    {"lists",
     "- item one with a fairly long line of text that wraps\n- **bold** item, `code`.\n"
     "  1. nested ordered with *emphasis* inside it and more words\n  2. second\n"
     "- [ ] task item with words\n- [x] done task\n\n3. loose start\n\n4. loose next "
     "with a paragraph long enough to wrap around"},
    {"quote",
     "> A quoted paragraph with **bold** text that is long enough to wrap at narrow "
     "widths.\n>\n> - quoted list item"},
    {"table_small", "| A | B |\n| --- | ---: |\n| 1 | two words |\n| **x** | `y` |"},
    {"table_wide",
     "| Name | Description | Value |\n| :--- | :---: | ---: |\n"
     "| alpha | the first entry in a table that is too wide | 1.0 |\n"
     "| beta | second **bold** entry with `code` | 22 |"},
    {"table_long_label",
     "| A header label longer than the limit | Short |\n| --- | --- |\n"
     "| a value with several words | v |\n| another | w |"},
    {"html", "Inline <b>html</b> tag and <span class=\"x\">span</span>.\n\n<div>\nraw block\n</div>"},
    {"entities", "&amp; &lt;tag&gt; &quot;q&quot; &nbsp;nbsp &#x1F600; &#38; &bogus; &#0;"},
    {"math", "Inline $a + b = c$ math and $$x^2$$ display, then words after it."},
    {"spaces", "a  b   c    d and tabs\there\tand\tthere then a**  b**"},
    {"latex_glue", "Value $x$, and $y$. Then $longer + math + expression$ wraps."},
    {"code_fence", "Before\n\n```\ncode line one\n  indented\n```\n\nAfter the fence words."},
    {"rule_and_empty", "Above\n\n---\n\n**\n\nBelow ** x"},
    {"keep_indent", "  indented line\n    more indent with words that wrap\nflush\n\n  second",
     true},
    {"nested_quote_list",
     "> 1. first item `with code` and a long tail of words\n>    > inner quote text words"},
    {"empty_spans", "a `` b ** c __ d [](e) f"},
    {"heading_in_list", "- # heading item words\n- plain"},
    // A delivered signal: an HTML block, its tag, body and closing tag each
    // on a line of its own.
    {"signal_block",
     "<signal source=\"scheduler\" from=\"scheduler\" schedule=\"sch-4\">\n"
     "(This scheduled prompt is late: it was due at 2026-12-31 15:56.) Check the build "
     "and report.\n</signal>"},
    {"html_newlines", "a <span\nclass=\"x\">b</span> c `code\nspan` d"},
};

const int kWidths[] = {20, 40, 80, 120};
constexpr int kGutterWidth = 40;
constexpr int kScreenHeight = 160;

const Theme& TestTheme() {
    static const Theme kTheme = Theme::Parse(
        R"({"name":"golden","colors":{"muted":"#808080","syntax_string":"#00aa00",)"
        R"("heading":"#0000ff","border_unfocused":"#444444","syntax_plain":"#aa5500",)"
        R"("system_message":"#999999","border_focused":"#ff00ff"}})",
        ColorDepth::Truecolor);
    return kTheme;
}

char ColorId(const ftxui::Color& color, std::vector<ftxui::Color>& seen) {
    if (color == ftxui::Color::Default) return '.';
    auto it = std::find(seen.begin(), seen.end(), color);
    if (it == seen.end()) it = seen.insert(seen.end(), color);
    return static_cast<char>('a' + (it - seen.begin()));
}

char Attributes(const ftxui::Cell& cell) {
    static constexpr char kAlphabet[] =
        ".123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ+/";
    const unsigned mask = (cell.bold ? 1U : 0U) | (cell.italic ? 2U : 0U) |
                          (cell.underlined ? 4U : 0U) | (cell.strikethrough ? 8U : 0U) |
                          (cell.dim ? 16U : 0U) | (cell.inverted ? 32U : 0U);
    return kAlphabet[mask];
}

// Every cell of the screen, a row per line: characters ('_' for a cell
// nothing drew a character into -- a wide glyph's placeholder, or a cell
// left blank), then foreground colours (a letter per distinct colour, '.'
// for none) and attributes, and background colours only on a row that has
// one. Untouched cells at a row's end and untouched rows at the bottom are
// dropped.
std::string Cells(const ftxui::Screen& screen) {
    std::vector<ftxui::Color> seen;
    std::vector<std::string> rows;
    std::size_t last_drawn = 0;
    for (int y = 0; y < screen.dimy(); ++y) {
        int end = screen.dimx();
        while (end > 0) {
            const ftxui::Cell& cell = screen.PixelAt(end - 1, y);
            if (!cell.character.empty() || cell.foreground_color != ftxui::Color::Default ||
                cell.background_color != ftxui::Color::Default || Attributes(cell) != '.') {
                break;
            }
            --end;
        }
        std::string chars;
        std::string fg;
        std::string bg;
        std::string attrs;
        bool has_bg = false;
        for (int x = 0; x < end; ++x) {
            const ftxui::Cell& cell = screen.PixelAt(x, y);
            chars += cell.character.empty() ? std::string("_") : cell.character;
            fg += ColorId(cell.foreground_color, seen);
            bg += ColorId(cell.background_color, seen);
            has_bg = has_bg || bg.back() != '.';
            attrs += Attributes(cell);
        }
        std::string row = std::move(chars);
        for (const std::string* part : {&fg, &attrs, &bg}) {
            if (part == &bg && !has_bg) break;
            row += '|';
            row += *part;
        }
        row += '\n';
        rows.push_back(std::move(row));
        if (end > 0) last_drawn = rows.size();
    }
    std::string out;
    for (std::size_t i = 0; i < last_drawn; ++i) out += rows[i];
    return out;
}

ftxui::Element RenderDoc(const Doc& doc) {
    markdown_md4c::MarkdownRenderer renderer(&TestTheme(), nullptr);
    plugins::MarkdownOptions options;
    options.keep_indent = doc.keep_indent;
    return renderer.Render(doc.markdown, options);
}

std::string Draw(const ftxui::Element& element, int width) {
    ftxui::Screen screen(width, kScreenHeight);
    ftxui::Render(screen, element);
    return Cells(screen);
}

// Every case, by name, in a fixed order.
std::vector<std::pair<std::string, std::string>> AllCases() {
    std::vector<std::pair<std::string, std::string>> cases;
    for (const Doc& doc : kDocs) {
        for (const int width : kWidths) {
            std::string name = doc.name;
            name += " w=";
            name += std::to_string(width);
            cases.emplace_back(name, Draw(RenderDoc(doc), width));
            // Beside a gutter: the layout a chat row gives it.
            if (width != kGutterWidth) continue;
            const ftxui::Element guttered =
                ftxui::hbox({ftxui::text("| "), RenderDoc(doc) | ftxui::flex});
            name += " gutter";
            cases.emplace_back(name, Draw(guttered, width));
        }
        // A drag selection across a few rows, forward and backward: the cells
        // it highlights and the text it collects.
        for (const bool backward : {false, true}) {
            ftxui::Screen screen(40, kScreenHeight);
            ftxui::Selection selection = backward ? ftxui::Selection(25, 3, 3, 0)
                                                  : ftxui::Selection(3, 0, 25, 3);
            const ftxui::Element element = RenderDoc(doc);
            ftxui::Render(screen, element.get(), selection);
            std::string name = doc.name;
            name += backward ? " w=40 selection backward" : " w=40 selection";
            std::string cells = Cells(screen);
            cells += "parts: ";
            cells += selection.GetParts();
            cells += '\n';
            cases.emplace_back(std::move(name), std::move(cells));
        }
    }
    return cases;
}

std::string Serialize(const std::vector<std::pair<std::string, std::string>>& cases) {
    std::string out;
    for (const auto& [name, cells] : cases) {
        out += "=== ";
        out += name;
        out += '\n';
        out += cells;
    }
    return out;
}

std::map<std::string, std::string> Parse(const std::string& text) {
    std::map<std::string, std::string> cases;
    std::istringstream in(text);
    std::string line;
    std::string* current = nullptr;
    while (std::getline(in, line)) {
        // A case's header; a drawn row always carries its '|' columns.
        if (line.rfind("=== ", 0) == 0 && line.find('|') == std::string::npos) {
            current = &cases[line.substr(4)];
            continue;
        }
        if (current != nullptr) {
            *current += line;
            *current += '\n';
        }
    }
    return cases;
}

}  // namespace

TEST_CASE("markdown renders cell for cell what the golden file holds", "[markdown_golden]") {
    const auto cases = AllCases();
    const std::filesystem::path path = GoldenPath();
    if (std::getenv("MINIMAL_UPDATE_GOLDEN") != nullptr) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out << Serialize(cases);
        out.close();
        REQUIRE(out.good());
        WARN("rewrote " << path.string() << " -- review the diff before committing it");
        return;
    }
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    const auto golden =
        Parse(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
    CHECK(golden.size() == cases.size());
    for (const auto& [name, cells] : cases) {
        const auto found = golden.find(name);
        INFO(name << "\n--- drawn\n" << cells);
        REQUIRE(found != golden.end());
        CHECK(found->second == cells);
    }
}
