#include "answer_field.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <utility>

#include <ftxui/dom/node.hpp>

#include "minimal/client/sdk/utf8.hpp"
#include "policy.hpp"

namespace minimal::ask_view {

namespace {

using minimal::client::IsControlCodePoint;
using minimal::client::Utf8CharColumnWidth;
using minimal::client::Utf8ColumnWidth;
using minimal::client::Utf8Decode;

// The columns of "❯ " on the first row ("↑ "/"↓ " where rows hide
// above/below, else blank), and the cell the caret past a row's last glyph
// needs: what the glyphs take, not judgment calls.
constexpr std::size_t kGutterColumns = 2;  // NOLINT(readability-magic-numbers)
constexpr std::size_t kCaretColumns = 1;   // NOLINT(readability-magic-numbers)

// Wraps the logical line [begin, end) onto `rows`.
void WrapLine(std::string_view text, std::size_t begin, std::size_t end, std::size_t width,
              std::vector<AnswerRow>& rows) {
    std::size_t row_begin = begin;
    std::size_t column = 0;
    // The row's last break point: after a space that follows a word, so a
    // SOFT break never leaves a row of nothing but spaces. A run of leading
    // spaces wider than the field has no such point and is cut where it
    // overflows, like any over-long word -- its rows are only spaces.
    std::size_t after_space = std::string_view::npos;
    bool row_has_word = false;
    std::size_t i = begin;
    while (i < end) {
        const std::size_t start = i;
        const char32_t cp = Utf8Decode(text, i);
        const std::size_t cp_width = Utf8CharColumnWidth(cp);
        // A space that overflows a row with a word on it is the break
        // itself: it ends the row (in the caret's column), and the next word
        // starts the next one whole.
        if (cp == U' ' && row_has_word && column + cp_width > width) {
            rows.push_back({row_begin, i});
            row_begin = i;
            column = 0;
            after_space = std::string_view::npos;
            row_has_word = false;
            continue;
        }
        // A zero-width code point (a combining mark, a joiner) stays with
        // the glyph it belongs to, even on a row already over the width.
        while (cp_width > 0 && column + cp_width > width && start > row_begin) {
            const bool soft = after_space != std::string_view::npos;
            const std::size_t cut = soft ? after_space : start;
            rows.push_back({row_begin, cut});
            row_begin = cut;
            after_space = std::string_view::npos;
            // What a soft break carries over is the word it did not split.
            row_has_word = start > row_begin;
            column = Utf8ColumnWidth(text.substr(row_begin, start - row_begin));
        }
        column += cp_width;
        if (cp != U' ') {
            row_has_word = true;
        } else if (row_has_word) {
            after_space = i;
        }
    }
    rows.push_back({row_begin, end});
}

// A row's text as drawn: text() draws a tab as nothing and a control
// character raw (ESC reaching the terminal), while the layout counts a tab as
// one column and a control character as none. Display only: the answer keeps
// both.
std::string Shown(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t start = i;
        const char32_t cp = Utf8Decode(raw, i);
        if (cp == U'\t') {
            out += ' ';
        } else if (!IsControlCodePoint(cp)) {
            out.append(raw.substr(start, i - start));
        }
    }
    return out;
}

// Lays its content out at the width it is given. The content's height
// depends on that width, which FTXUI hands out only after asking for the
// requirement: like the SDK's WrappedLine, the node asks for another layout
// pass whenever the width it got differs from the one it built for.
class WidthBoundNode final : public ftxui::Node {
public:
    // `drawn`: called once the element is drawn -- after the last build, at
    // the width it was drawn at (earlier passes are guesses).
    WidthBoundNode(std::function<ftxui::Element(int)> build, std::function<void()> drawn,
                   int natural_width)
        : build_(std::move(build)), drawn_(std::move(drawn)), natural_width_(natural_width) {}

    void ComputeRequirement() override {
        built_width_ = width_ > 0 ? width_ : natural_width_;
        children_ = {build_(built_width_)};
        children_[0]->ComputeRequirement();
        requirement_ = children_[0]->requirement();
        // Its full width when there is room, like text(); narrower before
        // anything else when there is not -- it wraps.
        requirement_.min_x = natural_width_;
        requirement_.flex_shrink_x = 1;
    }

    void SetBox(ftxui::Box box) override {
        Node::SetBox(box);
        width_ = box.x_max - box.x_min + 1;
        children_[0]->SetBox(box);
    }

    void Check(Status* status) override {
        Node::Check(status);
        if (width_ != built_width_) status->need_iteration = true;
    }

    void Render(ftxui::Screen& screen) override {
        Node::Render(screen);
        drawn_();
    }

private:
    std::function<ftxui::Element(int)> build_;
    std::function<void()> drawn_;
    int natural_width_ = 0;
    int built_width_ = 0;
    int width_ = 0;   // the box width last assigned; 0 before the first layout
};

}  // namespace

AnswerLayout LayoutAnswer(std::string_view text, std::size_t cursor, std::size_t width) {
    width = std::max<std::size_t>(width, 1);
    cursor = std::min(cursor, text.size());
    AnswerLayout layout;
    for (std::size_t begin = 0;;) {
        const std::size_t newline = text.find('\n', begin);
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        WrapLine(text, begin, end, width, layout.rows);
        if (newline == std::string_view::npos) break;
        begin = newline + 1;
    }
    const auto& rows = layout.rows;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        // A wrap point is both this row's end and the next row's start: the
        // caret there belongs to the next row. A line's end is only its own.
        const bool wraps_on = r + 1 < rows.size() && rows[r + 1].begin == rows[r].end;
        if (cursor >= rows[r].begin &&
            (cursor < rows[r].end || (cursor == rows[r].end && !wraps_on))) {
            layout.cursor_row = r;
            layout.cursor_col =
                Utf8ColumnWidth(text.substr(rows[r].begin, cursor - rows[r].begin));
            break;
        }
    }
    return layout;
}

std::vector<std::string> AnswerDisplayLines(std::string_view text) {
    std::vector<std::string> lines;
    for (std::size_t begin = 0;;) {
        const std::size_t newline = text.find('\n', begin);
        const std::size_t end = newline == std::string_view::npos ? text.size() : newline;
        lines.push_back(minimal::client::StripControlChars(
            minimal::client::ExpandTabs(text.substr(begin, end - begin))));
        if (newline == std::string_view::npos) break;
        begin = newline + 1;
    }
    return lines;
}

std::size_t AnswerWindow(const AnswerLayout& layout, std::size_t first_row,
                         std::size_t max_rows) {
    const std::size_t cap = std::max<std::size_t>(max_rows, 1);
    const std::size_t count = layout.rows.size();
    std::size_t first = std::min(first_row, count > cap ? count - cap : std::size_t{0});
    if (layout.cursor_row < first) first = layout.cursor_row;
    if (layout.cursor_row >= first + cap) first = layout.cursor_row - cap + 1;
    return first;
}

ftxui::Element AnswerField(const std::string& answer, int cursor, bool focused,
                           std::size_t& first_row, const std::string& placeholder,
                           const minimal::client::Theme& theme) {
    using namespace ftxui;
    // Copied: the element may be laid out more than once, and owes the
    // modal's state nothing but the window's top.
    auto content = std::make_shared<const std::string>(answer);
    const std::size_t caret =
        static_cast<std::size_t>(std::clamp(cursor, 0, static_cast<int>(answer.size())));
    std::size_t widest = Utf8ColumnWidth(placeholder);
    for (std::size_t begin = 0; begin <= answer.size();) {
        const std::size_t newline = answer.find('\n', begin);
        const std::size_t end = newline == std::string::npos ? answer.size() : newline;
        widest = std::max(widest, Utf8ColumnWidth(std::string_view(answer).substr(begin, end - begin)));
        if (newline == std::string::npos) break;
        begin = newline + 1;
    }
    const int natural_width = static_cast<int>(widest + kGutterColumns + kCaretColumns);

    // Focused: the terminal's bar cursor AND a painted cell, like the
    // prompt's caret. Unfocused: no caret, and no focus to pull the modal's
    // scroll away from the list that has the keys.
    const Decorator caret_style =
        focused ? minimal::client::CaretStyle(theme) | Decorator(focusCursorBarBlinking)
                : Decorator(nothing);
    const Decorator muted = minimal::client::Muted(theme);
    const Color mark = theme.ColorFor(focused ? "border_focused" : "border_unfocused");
    // Each build's window top, kept only once drawn: the first build of every
    // frame is at the natural width (a guess), and persisting its window
    // would move the real one.
    const auto window = std::make_shared<std::size_t>(first_row);
    std::size_t* const window_top = &first_row;

    auto build = [content, caret, caret_style, muted, mark, placeholder, window,
                  window_top](int width) -> Element {
        const std::string_view all = *content;
        if (all.empty()) {
            *window = 0;
            // The placeholder, with the caret parked on its first glyph.
            std::size_t first_end = 0;
            if (!placeholder.empty()) Utf8Decode(placeholder, first_end);
            return hbox({text("❯ ") | color(mark) | bold,
                         text(placeholder.substr(0, first_end)) | muted | caret_style,
                         text(placeholder.substr(first_end)) | muted});
        }
        const std::size_t columns = static_cast<std::size_t>(std::max(width, 0));
        const std::size_t text_width =
            columns > kGutterColumns + kCaretColumns ? columns - kGutterColumns - kCaretColumns
                                                     : 1;
        const AnswerLayout layout = LayoutAnswer(all, caret, text_width);
        const std::size_t first = AnswerWindow(layout, *window_top, kAnswerMaxRows);
        *window = first;
        const std::size_t last = std::min(layout.rows.size(), first + kAnswerMaxRows);

        Elements rows;
        for (std::size_t k = first; k < last; ++k) {
            const AnswerRow& row = layout.rows[k];
            const std::string_view raw = all.substr(row.begin, row.end - row.begin);
            Element body;
            if (k != layout.cursor_row) {
                body = text(Shown(raw));
            } else {
                // Split at the caret so the glyph under it carries the cursor.
                const std::size_t offset = caret - row.begin;
                std::size_t glyph_end = offset;
                if (glyph_end < raw.size()) Utf8Decode(raw, glyph_end);
                const std::string under =
                    offset < raw.size() ? Shown(raw.substr(offset, glyph_end - offset)) : " ";
                body = hbox({text(Shown(raw.substr(0, offset))),
                             text(under.empty() ? std::string(" ") : under) | caret_style,
                             text(Shown(raw.substr(glyph_end)))});
            }
            const bool top = k == first;
            const bool bottom = k + 1 == last;
            Element gutter = top && k == 0           ? text("❯ ") | color(mark) | bold
                             : top                   ? text("↑ ") | muted
                             : bottom && last < layout.rows.size() ? text("↓ ") | muted
                                                                   : text("  ");
            rows.push_back(hbox({std::move(gutter), std::move(body)}));
        }
        return vbox(std::move(rows));
    };
    return std::make_shared<WidthBoundNode>(
        std::move(build), [window, window_top] { *window_top = *window; }, natural_width);
}

}  // namespace minimal::ask_view
