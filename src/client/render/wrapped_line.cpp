#include "minimal/client/sdk/wrapped_line.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <ftxui/screen/string.hpp>

#include "minimal/client/sdk/policy.hpp"

namespace minimal::client {

namespace {

// A line's glyphs, stored once: their UTF-8 back to back in one string, and
// per glyph only where it ends there (glyph_ends_) and whether it is wide
// (wide_; ftxui's Utf8ToGlyphs follows a full-width glyph with an empty
// placeholder cell, which is how that is read). A string and a color per
// glyph cost ~40 bytes for a one-byte character; a code block is thousands
// of glyphs, cached for every row of every tab's scrollback.
// The color a stretch of glyphs takes, from glyph `first` to the next run's.
struct ColorRun {
    std::size_t first = 0;
    ftxui::Color color;
};

// The wrap marker's glyphs: the same for every line, so split once.
const std::vector<std::string>& MarkerGlyphs() {
    static const std::vector<std::string> kGlyphs = ftxui::Utf8ToGlyphs(std::string(kWrapMarker));
    return kGlyphs;
}

class WrappedLineNode : public ftxui::Node {
public:
    WrappedLineNode(const std::vector<TextRun>& runs, ftxui::Color marker_color)
        : marker_color_(marker_color) {
        for (const TextRun& run : runs) {
            if (colors_.empty() || colors_.back().color != run.color) {
                if (!colors_.empty() && colors_.back().first == glyph_ends_.size()) {
                    colors_.back().color = run.color;   // the previous run drew nothing
                } else {
                    colors_.push_back({glyph_ends_.size(), run.color});
                }
            }
            // Tabs split the run before it becomes glyphs (Utf8ToGlyphs drops
            // them): each goes to the next stop, as ExpandTabs would -- a
            // caller that did not expand first lost its indentation.
            std::string_view rest = run.text;
            while (true) {
                const std::size_t tab = rest.find('\t');
                AddGlyphs(rest.substr(0, tab));
                if (tab == std::string_view::npos) break;
                const int stop = static_cast<int>(kTabStopColumns);
                for (int pad = stop - natural_width_ % stop; pad > 0; --pad) {
                    if (!AddGlyph(" ", false)) break;
                }
                rest.remove_prefix(tab + 1);
            }
        }
        text_.shrink_to_fit();
        glyph_ends_.shrink_to_fit();
        wide_.shrink_to_fit();
        colors_.shrink_to_fit();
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
        std::size_t run = 0;   // the color run the glyph is in: glyphs come in order
        Layout(width_, [&](int row, int column, const Placed* glyph) {
            const int y = box_.y_min + row;
            if (y > box_.y_max) return;
            const auto put = [&](int x, std::string_view text, int width, ftxui::Color color) {
                if (x + width - 1 > box_.x_max) return;
                auto& cell = screen.CellAt(x, y);
                cell.character = text;
                if (color != ftxui::Color::Default) cell.foreground_color = color;
                if (width == 2) screen.CellAt(x + 1, y).character = "";
            };
            if (glyph == nullptr) {   // a continuation row's marker
                int x = box_.x_min;
                for (const std::string& cell : MarkerGlyphs()) put(x++, cell, 1, marker_color_);
                return;
            }
            while (run + 1 < colors_.size() && colors_[run + 1].first <= glyph->index) ++run;
            put(box_.x_min + column, glyph->text, glyph->width, colors_[run].color);
        });
    }

private:
    // One glyph as Layout hands it out.
    struct Placed {
        std::size_t index;
        std::string_view text;
        int width;
    };

    // False, and the line ends here, once its text would outgrow what a
    // glyph's end offset holds: past 4 GiB in one line, no cell shows more.
    bool AddGlyph(std::string_view glyph, bool wide) {
        if (glyph.size() > std::numeric_limits<std::uint32_t>::max() - text_.size()) return false;
        text_ += glyph;
        glyph_ends_.push_back(static_cast<std::uint32_t>(text_.size()));
        wide_.push_back(wide);
        natural_width_ += wide ? 2 : 1;
        return true;
    }

    void AddGlyphs(std::string_view text) {
        const std::vector<std::string> cells = ftxui::Utf8ToGlyphs(std::string(text));
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (cells[i].empty()) continue;   // the placeholder, counted below
            if (!AddGlyph(cells[i], i + 1 < cells.size() && cells[i + 1].empty())) return;
        }
    }

    // Lays the glyphs out `width` cells wide, handing each one's row and
    // column to `place` (null: count only), and a continuation row's marker
    // as a null glyph at column 0. Returns the rows used. A width with no
    // room past the marker for the widest glyph does not wrap: one row,
    // clipped at the edge like text().
    template <typename Place>
    int Layout(int width, Place&& place) const {
        const int marker = static_cast<int>(MarkerGlyphs().size());
        const bool wraps = width >= marker + 2;
        int row = 0;
        int column = 0;
        std::size_t start = 0;
        for (std::size_t i = 0; i < glyph_ends_.size(); ++i) {
            const int glyph_width = wide_[i] ? 2 : 1;
            if (wraps && column + glyph_width > width) {
                ++row;
                column = marker;
                if constexpr (!std::is_same_v<std::decay_t<Place>, std::nullptr_t>) {
                    place(row, 0, nullptr);
                }
            }
            if constexpr (!std::is_same_v<std::decay_t<Place>, std::nullptr_t>) {
                const Placed placed{
                    i, std::string_view(text_).substr(start, glyph_ends_[i] - start), glyph_width};
                place(row, column, &placed);
            }
            start = glyph_ends_[i];
            column += glyph_width;
        }
        return row + 1;
    }

    std::string text_;
    std::vector<std::uint32_t> glyph_ends_;   // one past each glyph's last byte in text_
    std::vector<bool> wide_;                  // packed: a bit per glyph
    std::vector<ColorRun> colors_;
    ftxui::Color marker_color_;
    int natural_width_ = 0;
    int width_ = 0;   // the box width last assigned; 0 before the first layout
};

}  // namespace

ftxui::Element WrappedLine(std::vector<TextRun> runs, ftxui::Color marker_color) {
    return std::make_shared<WrappedLineNode>(runs, marker_color);
}

}  // namespace minimal::client
