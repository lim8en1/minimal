// markdown-md4c's InlineFlow against the ftxui layout it replaces: a flexbox
// of one element per word, a glued word an hbox of its pieces, each piece
// ftxui::text inside its decorators. Random lines, drawn both ways at many
// widths, bare, beside a list marker and under a selection, must match cell
// for cell -- so an ftxui upgrade that changes the flexbox shows up here.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/dom/selection.hpp>
#include <ftxui/screen/screen.hpp>

#include "inline_flow.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"

using minimal::client::TextRun;
using minimal::client::WrappedLine;
using minimal::client::markdown_md4c::CellStyle;
using minimal::client::markdown_md4c::InlineFlow;

namespace {

ftxui::Element Decorated(ftxui::Element element, const CellStyle& style) {
    for (std::size_t i = style.color_count; i-- > 0;) {
        element = element | ftxui::color(style.colors[i]);
    }
    if (style.bold) element = element | ftxui::bold;
    if (style.italic) element = element | ftxui::italic;
    if (style.strikethrough) element = element | ftxui::strikethrough;
    if (style.underlined) element = element | ftxui::underlined;
    return element;
}

struct Piece {
    std::string text;
    CellStyle style;
};

// One flexbox child: text pieces, or an Element of its own.
struct Item {
    std::vector<Piece> pieces;
    bool own_element = false;   // a word that breaks, a text with a newline
    bool breaks = false;
};

ftxui::Element ItemElement(const Item& item) {
    // Only a breaking item's first piece breaks: the pieces glued to it are
    // short.
    const auto piece_element = [&](std::size_t i) {
        const std::string& text = item.pieces[i].text;
        ftxui::Element element = item.breaks && i == 0
                                     ? WrappedLine({TextRun{text}}, ftxui::Color::Red)
                                     : ftxui::text(text);
        return Decorated(std::move(element), item.pieces[i].style);
    };
    ftxui::Element element = piece_element(0);
    for (std::size_t i = 1; i < item.pieces.size(); ++i) {
        element = ftxui::hbox({std::move(element), piece_element(i)});
    }
    return element;
}

ftxui::Element Reference(const std::vector<Item>& items) {
    ftxui::Elements children;
    for (const Item& item : items) children.push_back(ItemElement(item));
    return ftxui::flexbox(std::move(children));
}

ftxui::Element Flow(const std::vector<Item>& items) {
    InlineFlow flow;
    for (const Item& item : items) {
        if (item.own_element) {
            flow.AddElement(ItemElement(item));
            continue;
        }
        for (std::size_t i = 0; i < item.pieces.size(); ++i) {
            flow.AddText(item.pieces[i].text, item.pieces[i].style, i != 0);
        }
    }
    return std::move(flow).Build();
}

std::vector<Item> RandomLine(std::mt19937& rng) {
    static const char* const kWords[] = {
        "a ", "word ", "words", "x", "", " ", "(", "),", "日本 ", "語", "e\xCC\x81 ",
        "tab\there ", "longishword ", "👍🏽", "the_end. ", "  ",
    };
    CellStyle plain;
    CellStyle code;
    code.colors[0] = ftxui::Color::RGB(0, 170, 0);
    code.color_count = 1;
    CellStyle link;
    link.underlined = true;
    CellStyle muted_bold;
    muted_bold.colors[0] = ftxui::Color::RGB(128, 128, 128);
    muted_bold.colors[1] = ftxui::Color::RGB(0, 170, 0);
    muted_bold.color_count = 2;
    muted_bold.bold = true;
    muted_bold.italic = true;
    CellStyle struck;
    struck.strikethrough = true;
    struck.colors[0] = ftxui::Color::RGB(200, 0, 0);
    struck.colors[1] = ftxui::Color::RGBA(10, 20, 30, 128);   // blends over the first
    struck.color_count = 2;
    const CellStyle styles[] = {plain, code, link, muted_bold, struck};
    const auto pick = [&](std::size_t n) {
        return static_cast<std::size_t>(std::uniform_int_distribution<std::size_t>(0, n - 1)(rng));
    };

    std::vector<Item> items(2 + pick(14));
    for (Item& item : items) {
        const std::size_t kind = pick(12);
        if (kind == 0) {   // a long word that breaks, maybe glued
            item.own_element = true;
            item.breaks = true;
            item.pieces.push_back({"https://example.com/a/rather/long/path/here", styles[pick(5)]});
        } else if (kind == 1) {   // a text holding a newline (an HTML block's)
            item.own_element = true;
            item.pieces.push_back({"\n", styles[pick(5)]});
        }
        const std::size_t pieces = item.own_element ? pick(2) : 1 + pick(3);
        for (std::size_t p = 0; p < pieces; ++p) {
            item.pieces.push_back({kWords[pick(std::size(kWords))], styles[pick(5)]});
        }
    }
    return items;
}

std::string Cells(const ftxui::Screen& screen) {
    std::string out;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 0; x < screen.dimx(); ++x) {
            const ftxui::Cell& cell = screen.PixelAt(x, y);
            out += cell.character.empty() ? std::string("_") : cell.character;
            out += cell.foreground_color.Print(false);
            out += static_cast<char>('a' + (cell.bold ? 1 : 0) + (cell.italic ? 2 : 0) +
                                     (cell.underlined ? 4 : 0) + (cell.strikethrough ? 8 : 0) +
                                     (cell.inverted ? 16 : 0));
        }
        out += '\n';
    }
    return out;
}

std::string Draw(const ftxui::Element& element, int width, bool marker, int selection) {
    const ftxui::Element root =
        marker ? ftxui::hbox({ftxui::text("- "), element}) : element;
    ftxui::Screen screen(width, 24);
    if (selection == 0) {
        ftxui::Render(screen, root);
        return Cells(screen);
    }
    ftxui::Selection selected = selection > 0 ? ftxui::Selection(3, 0, width / 2, 2)
                                              : ftxui::Selection(width - 1, 3, 1, 1);
    ftxui::Render(screen, root.get(), selected);
    std::string out = Cells(screen);
    out += selected.GetParts();
    return out;
}

}  // namespace

TEST_CASE("InlineFlow draws what a flexbox of its words drew", "[markdown_md4c][inline_flow]") {
    std::mt19937 rng(170);   // fixed: a failure reproduces
    for (int line = 0; line < 300; ++line) {
        const std::vector<Item> items = RandomLine(rng);
        for (const int width : {1, 2, 5, 9, 13, 20, 33, 47, 80}) {
            for (const bool marker : {false, true}) {
                for (const int selection : {0, 1, -1}) {
                    INFO("line " << line << " width " << width << " marker " << marker
                                 << " selection " << selection);
                    CHECK(Draw(Flow(items), width, marker, selection) ==
                          Draw(Reference(items), width, marker, selection));
                }
            }
        }
    }
}
