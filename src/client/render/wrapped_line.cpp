#include "minimal/client/sdk/wrapped_line.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

#include "minimal/client/sdk/policy.hpp"

namespace minimal::client {

namespace {

// One glyph and the cells it covers: ftxui's Utf8ToGlyphs follows a
// full-width glyph with an empty placeholder cell, which is how its width is
// read here.
struct Glyph {
    std::string text;
    int width = 1;
    ftxui::Color color;
};

class WrappedLineNode : public ftxui::Node {
public:
    WrappedLineNode(const std::vector<TextRun>& runs, ftxui::Color marker_color)
        : marker_(ftxui::Utf8ToGlyphs(kWrapMarker)), marker_color_(marker_color) {
        for (const TextRun& run : runs) {
            // Tabs split the run before it becomes glyphs (Utf8ToGlyphs drops
            // them): each goes to the next stop, as ExpandTabs would -- a
            // caller that did not expand first lost its indentation.
            std::string_view rest = run.text;
            while (true) {
                const std::size_t tab = rest.find('\t');
                AddGlyphs(rest.substr(0, tab), run.color);
                if (tab == std::string_view::npos) break;
                const int stop = static_cast<int>(kTabStopColumns);
                for (int pad = stop - natural_width_ % stop; pad > 0; --pad) {
                    glyphs_.push_back({" ", 1, run.color});
                    ++natural_width_;
                }
                rest.remove_prefix(tab + 1);
            }
        }
    }

    void ComputeRequirement() override {
        requirement_ = {};
        requirement_.min_x = natural_width_;
        requirement_.flex_shrink_x = 1;
        // The width this node was last laid out at (the previous iteration's,
        // or the previous frame's -- highlighted lines are cached and reused);
        // never laid out yet, its full width. Check() asks for another pass
        // when the width it then gets needs a different row count.
        requirement_.min_y = Layout(width_ > 0 ? width_ : natural_width_, nullptr);
    }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        width_ = box.x_max - box.x_min + 1;
    }

    void Check(Status* status) override {
        Node::Check(status);
        if (Layout(width_, nullptr) != requirement_.min_y) status->need_iteration = true;
    }

    void Render(ftxui::Screen& screen) override {
        Layout(width_, [&](int row, int column, const Glyph* glyph) {
            const int y = box_.y_min + row;
            if (y > box_.y_max) return;
            const auto put = [&](int x, const std::string& text, int width, ftxui::Color color) {
                if (x + width - 1 > box_.x_max) return;
                auto& cell = screen.CellAt(x, y);
                cell.character = text;
                if (color != ftxui::Color::Default) cell.foreground_color = color;
                if (width == 2) screen.CellAt(x + 1, y).character = "";
            };
            if (glyph == nullptr) {   // a continuation row's marker
                int x = box_.x_min;
                for (const std::string& cell : marker_) put(x++, cell, 1, marker_color_);
                return;
            }
            put(box_.x_min + column, glyph->text, glyph->width, glyph->color);
        });
    }

private:
    void AddGlyphs(std::string_view text, ftxui::Color color) {
        const std::vector<std::string> cells = ftxui::Utf8ToGlyphs(std::string(text));
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (cells[i].empty()) continue;   // the placeholder, counted below
            const int width = i + 1 < cells.size() && cells[i + 1].empty() ? 2 : 1;
            glyphs_.push_back({cells[i], width, color});
            natural_width_ += width;
        }
    }

    // Lays the glyphs out `width` cells wide, handing each one's row and
    // column to `place` (null: count only), and a continuation row's marker
    // as a null glyph at column 0. Returns the rows used. A width with no
    // room past the marker for the widest glyph does not wrap: one row,
    // clipped at the edge like text().
    template <typename Place>
    int Layout(int width, Place&& place) const {
        const int marker = static_cast<int>(marker_.size());
        const bool wraps = width >= marker + 2;
        int row = 0;
        int column = 0;
        for (const Glyph& glyph : glyphs_) {
            if (wraps && column + glyph.width > width) {
                ++row;
                column = marker;
                if constexpr (!std::is_same_v<std::decay_t<Place>, std::nullptr_t>) {
                    place(row, 0, nullptr);
                }
            }
            if constexpr (!std::is_same_v<std::decay_t<Place>, std::nullptr_t>) {
                place(row, column, &glyph);
            }
            column += glyph.width;
        }
        return row + 1;
    }

    std::vector<Glyph> glyphs_;
    std::vector<std::string> marker_;
    ftxui::Color marker_color_;
    int natural_width_ = 0;
    int width_ = 0;   // the box width last assigned; 0 before the first layout
};

}  // namespace

ftxui::Element WrappedLine(std::vector<TextRun> runs, ftxui::Color marker_color) {
    return std::make_shared<WrappedLineNode>(runs, marker_color);
}

}  // namespace minimal::client
