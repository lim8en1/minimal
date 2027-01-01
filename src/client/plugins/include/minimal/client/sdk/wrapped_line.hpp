#pragma once

// One logical line of text -- a line of code, a diff line, a line of tool
// output -- drawn at whatever width its box gets: a line wider than that
// continues on the next row behind a muted marker, instead of losing its tail
// at the edge with nothing on screen to say so. The text itself is never
// rewritten (copying takes the source, not the screen), so the marker is
// presentation only.

#include <string>
#include <string_view>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/color.hpp>

namespace minimal::client {

// A stretch of the line in one foreground color; Color::Default leaves the
// color to the decorators around the line (a block's base color).
struct TextRun {
    std::string text;
    ftxui::Color color = ftxui::Color::Default;
};

// What a continuation row starts with.
inline constexpr std::string_view kWrapMarker = "↪ ";

// Asks for its full width like text() does, so a parent with room lays it out
// on one row, and shrinks before its fixed-width siblings (a gutter, an
// indent) when there is not; then takes as many rows as the width it got
// needs. A box too narrow for the marker plus a two-column character (under
// four columns) clips like text().
ftxui::Element WrappedLine(std::vector<TextRun> runs, ftxui::Color marker_color);

}  // namespace minimal::client
