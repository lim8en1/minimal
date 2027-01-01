#include "notice_line.hpp"

#include <string>
#include <string_view>
#include <utility>

#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/wrapped_line.hpp"
#include "notice_line_policy.hpp"

namespace minimal::client::notice_line {
namespace {

// One notice: a vbox of per-line rows in a capped, scrollable viewport.
// `hits` (the persistent notice): its first line ends in an [x] reflected
// into hits.close, which core hit-tests on the next click.
ftxui::Element RenderOne(const CommandNotice& notice, const Theme& theme,
                         plugins::NoticeLineHits* hits) {
    using namespace ftxui;
    Elements lines;
    std::string_view remaining(notice.message);
    std::size_t pos = 0;
    // At least one row, even for an empty message: a persistent notice must
    // stay visible with its [x] until core drops it (render.hpp).
    do {
        const std::size_t newline = remaining.find('\n', pos);
        const std::size_t end = newline == std::string_view::npos ? remaining.size() : newline;
        // One row per line, not one text() over the whole message: text()
        // declares itself ONE row tall regardless of embedded '\n's, so a
        // multi-line notice drew past its row over whatever came below.
        // WrappedLine: a line wider than the terminal wraps inside the
        // viewport instead of losing its tail -- an error's END is often the
        // useful part. paragraph() broke only at spaces, so a long path or
        // URL still lost it, and it folded the leading space away. Tabs go to
        // their stops; a CRLF's CR and other controls are dropped.
        Element line = WrappedLine(
            {TextRun{" " + StripControlChars(ExpandTabs(remaining.substr(pos, end - pos)))}},
            MutedColor(theme));
        if (hits != nullptr && lines.empty()) {
            // In a vbox of its own: an hbox gives every child its full
            // height, and the reflected box spanned each wrapped row of the
            // line -- a click at a continuation row's end closed the notice.
            line = hbox({std::move(line) | flex,
                         vbox({text(" [x] ") | bold | reflect(*hits->close), filler()})});
            hits->close_drawn = true;
        }
        lines.push_back(std::move(line));
        // Past the cap nothing more shows: one line over keeps the scroll
        // indicator saying so, and a long message is not laid out whole
        // every frame.
        if (lines.size() > static_cast<std::size_t>(kNoticeMaxHeight)) break;
        if (newline == std::string_view::npos) break;
        pos = newline + 1;
    } while (pos < remaining.size());
    // size AFTER yframe (not the reverse): with size first the frame believes
    // there is nothing to scroll and content below the cap is clipped;
    // yframe-first keeps the whole height inside the frame, so the cap is a
    // viewport.
    return vbox(std::move(lines)) | yframe | size(HEIGHT, LESS_THAN, kNoticeMaxHeight) |
           vscroll_indicator | bgcolor(theme.ColorFor("status_bar_bg")) |
           color(notice.is_error ? theme.ColorFor("error") : theme.ColorFor("system_message"));
}

}  // namespace

ftxui::Element Line::Render(const plugins::NoticeLineModel& model, const Theme& theme,
                            plugins::NoticeLineHits& hits) const {
    ftxui::Elements rows;
    if (model.persistent) rows.push_back(RenderOne(*model.persistent, theme, &hits));
    if (model.temporary) rows.push_back(RenderOne(*model.temporary, theme, nullptr));
    if (rows.empty()) return nullptr;
    return ftxui::vbox(std::move(rows));
}

}  // namespace minimal::client::notice_line
