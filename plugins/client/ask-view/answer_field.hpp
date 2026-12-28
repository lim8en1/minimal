#pragma once

// The picture of the "Type your own answer" field. FTXUI 7's Input draws one
// terminal row per LOGICAL line and never wraps, so a pasted JSON block ran
// off the modal's right edge and a long one pushed the questions and the
// hints off screen. The Input still owns every key (MakeAskModal); only its
// Render() output is replaced by this: the text wrapped to the field's width,
// at most kAnswerMaxRows tall, the window following the caret.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "policy.hpp"   // kAnswerMaxRows: the field's height cap

namespace minimal::ask_view {

// One drawn row: the bytes [begin, end) of the text. A '\n' belongs to no
// row; an empty logical line is an empty row.
struct AnswerRow {
    std::size_t begin = 0;
    std::size_t end = 0;
};

struct AnswerLayout {
    std::vector<AnswerRow> rows;   // never empty
    std::size_t cursor_row = 0;
    std::size_t cursor_col = 0;    // display columns from the row's start
};

// Word-aware greedy wrap to `width` display columns (a tab counts one, a
// control character none -- how the field draws them): a row breaks after
// its last space, or at the column limit inside a word wider than the row.
// `cursor` is a byte offset (InputOption::cursor_position); at a wrap point
// it sits at the start of the later row, at a line's end on that line.
AnswerLayout LayoutAnswer(std::string_view text, std::size_t cursor, std::size_t width);

// The first row of a window at most `max_rows` tall (at least one) that
// holds the caret, moved from `first_row` only as far as the caret needs:
// scrolling back up through a tall answer shows the rows below the caret
// too, and the window never hangs past the end once the text shrinks.
std::size_t AnswerWindow(const AnswerLayout& layout, std::size_t first_row,
                         std::size_t max_rows);

// A typed answer as display lines for text()/paragraph(): one per line of
// the answer, tabs expanded and control characters dropped (neither may
// reach the terminal raw). Never empty.
std::vector<std::string> AnswerDisplayLines(std::string_view text);

// The field, laid out at whatever width its box gets. `first_row` is the
// window's top, kept between frames (see AnswerWindow) -- it must outlive the
// element's render. Focused: a painted caret that also carries the terminal
// cursor and anchors an enclosing frame's scroll, as FTXUI's Input does.
ftxui::Element AnswerField(const std::string& answer, int cursor, bool focused,
                           std::size_t& first_row, const std::string& placeholder,
                           const minimal::client::Theme& theme);

}  // namespace minimal::ask_view
