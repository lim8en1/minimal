// markdown-md4c's InlineFlow against the ftxui layout it replaces: a flexbox
// of one element per word, a glued word an hbox of its pieces, each piece
// ftxui::text inside its decorators. Random lines, drawn both ways at many
// widths, bare, beside a list marker and under a selection, must match cell
// for cell -- so an ftxui upgrade that changes the flexbox shows up here.

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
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
    const auto colors = style.Colors();
    for (auto color = colors.rbegin(); color != colors.rend(); ++color) {
        element = element | ftxui::color(*color);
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
    code.AddColor(ftxui::Color::RGB(0, 170, 0));
    CellStyle link;
    link.underlined = true;
    CellStyle muted_bold;
    muted_bold.AddColor(ftxui::Color::RGB(128, 128, 128));
    muted_bold.AddColor(ftxui::Color::RGB(0, 170, 0));
    muted_bold.bold = true;
    muted_bold.italic = true;
    CellStyle struck;
    struck.strikethrough = true;
    struck.AddColor(ftxui::Color::RGB(200, 0, 0));
    struck.AddColor(ftxui::Color::RGBA(10, 20, 30, 128));   // blends over the first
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

// Where the line is drawn: as it is, beside a list marker, or scrolled half
// out of a short frame (boxes above the screen, cut by the stencil).
enum class Context { kBare, kMarker, kScrolled };

std::string Draw(const ftxui::Element& element, int width, Context context, int selection) {
    ftxui::Element root = element;
    if (context == Context::kMarker) root = ftxui::hbox({ftxui::text("- "), element});
    if (context == Context::kScrolled) {
        root = ftxui::vbox({element | ftxui::focusPositionRelative(0.0F, 0.5F)}) | ftxui::yframe |
               ftxui::size(ftxui::HEIGHT, ftxui::EQUAL, 3);
    }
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
        // Each laid out again and again at other widths, as a cached row is
        // on every resize: what the last layout left must not leak into the
        // next.
        const ftxui::Element flow = Flow(items);
        const ftxui::Element reference = Reference(items);
        for (const int width : {80, 1, 2, 5, 9, 13, 20, 33, 47, 9}) {
            for (const Context context : {Context::kBare, Context::kMarker, Context::kScrolled}) {
                for (const int selection : {0, 1, -1}) {
                    INFO("line " << line << " width " << width << " context "
                                 << static_cast<int>(context) << " selection " << selection);
                    CHECK(Draw(flow, width, context, selection) ==
                          Draw(reference, width, context, selection));
                }
            }
        }
    }
}

TEST_CASE("InlineFlow: text after an element item starts an item of its own",
          "[markdown_md4c][inline_flow]") {
    // An element item is whole: `glued` cannot reach into it, so the text
    // after one is drawn as the next word, never dropped.
    const auto built = [] {
        InlineFlow flow;
        flow.AddText("one ", CellStyle{}, false);
        flow.AddElement(ftxui::text("two "));
        flow.AddText("three", CellStyle{}, /*glued=*/true);
        return std::move(flow).Build();
    };
    const ftxui::Element reference =
        ftxui::flexbox({ftxui::text("one "), ftxui::text("two "), ftxui::text("three")});
    for (const int width : {5, 9, 20}) {
        INFO("width " << width);
        CHECK(Draw(built(), width, Context::kBare, 0) == Draw(reference, width, Context::kBare, 0));
    }
}

TEST_CASE("InlineFlow: a style holds at most kMaxColors colours, a builder one node",
          "[markdown_md4c][inline_flow]") {
    CellStyle style;
    for (std::size_t i = 0; i < CellStyle::kMaxColors + 2; ++i) {
        style.AddColor(ftxui::Color::RGB(static_cast<std::uint8_t>(i), 0, 0));
    }
    REQUIRE(style.Colors().size() == CellStyle::kMaxColors);
    CHECK(style.Colors().back() == ftxui::Color::RGB(CellStyle::kMaxColors - 1, 0, 0));
    // A copy would add to the node another builder holds.
    STATIC_CHECK_FALSE(std::is_copy_constructible_v<InlineFlow>);
    STATIC_CHECK_FALSE(std::is_copy_assignable_v<InlineFlow>);
}
