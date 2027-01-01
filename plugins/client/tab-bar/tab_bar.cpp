#include "tab_bar.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string_view>

#include <ftxui/screen/terminal.hpp>

#include "minimal/client/sdk/member_path.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/tool_status.hpp"
#include "policy.hpp"

namespace minimal::client::tab_bar {

TabBarWindow ComputeTabBarWindow(const std::vector<int>& cell_widths, int available_width,
                                 std::size_t focused_index, int marker_width) {
    const std::size_t n = cell_widths.size();
    TabBarWindow result;
    if (n == 0) return result;
    if (focused_index >= n) focused_index = n - 1;   // clamped: the nearest tab, the last

    // Does [start, end) fit, given markers reserved for whichever sides are
    // STILL hidden at those exact boundaries? Re-deriving marker need from
    // (start, end) every call -- rather than tracking it separately -- is
    // what makes reclaiming a marker's width, the instant its side reaches
    // the end of the list, fall out for free.
    const auto fits = [&](std::size_t start, std::size_t end) {
        int width = 0;
        for (std::size_t i = start; i < end; ++i) width += cell_widths[i];
        if (start > 0) width += marker_width;
        if (end < n) width += marker_width;
        return width <= available_width;
    };

    std::size_t start = focused_index;
    std::size_t end = focused_index + 1;
    if (!fits(start, end)) {
        // Not even the focused tab plus both markers fits -- degrade to
        // just the focused tab, with the hidden counts ZEROED so the
        // markers stay suppressed as documented: at this width the
        // markers themselves would eat the one visible cell, and the
        // non-zero counts (an old leftover) made RenderTabBar draw them
        // anyway, contradicting this comment.
        result.visible_start = start;
        result.visible_end = end;
        result.hidden_before = 0;
        result.hidden_after = 0;
        return result;
    }
    // Grow alternately -- right (what's next) then left -- one tab at a
    // time, re-checking fit() after each successful step so a marker
    // reclaimed by reaching an edge is immediately available to the OTHER
    // side too. Terminates: each iteration either grows the window by at
    // least one or leaves both `grew` branches false.
    bool grew = true;
    while (grew) {
        grew = false;
        if (end < n && fits(start, end + 1)) {
            ++end;
            grew = true;
        }
        if (start > 0 && fits(start - 1, end)) {
            --start;
            grew = true;
        }
    }
    result.visible_start = start;
    result.visible_end = end;
    result.hidden_before = start;
    result.hidden_after = n - end;
    return result;
}

namespace {

ftxui::Color StateColor(const std::string& state, bool active, const Theme& theme) {
    if (state == "waiting") return theme.ColorFor("attention");
    if (state == "error") return theme.ColorFor("error");
    if (state == "done") return theme.ColorFor("system_message");
    // Distinct roles for thinking and working -- one shared color left no way
    // to tell "composing a reply" from "a tool is running" without opening
    // the tools panel. Both animate the same spinner (StateGlyph): the
    // roles are the difference, so a theme should tell them apart.
    if (state == "thinking") return theme.ColorFor("thinking");
    if (state == "working") return theme.ColorFor("working");
    // "idle" and anything unknown: the body-text roles every other label
    // uses for active/inactive (border_unfocused, once used here, is a
    // hairline role: unreadable as text).
    return active ? theme.ColorFor("assistant_message") : theme.ColorFor("system_message");
}

// Animated for Thinking/Working, static otherwise -- the same spinner and
// the same ✓/✗ the tool rows use (tool_status.hpp), so "busy" and "done"
// read identically on the tab and in the transcript. Waiting keeps its own
// '!' glyph (RenderTabCell's attention_glyph, unchanged) -- this function
// never emits a second signal for it.
std::string StateGlyph(const std::string& state) {
    if (state == "thinking" || state == "working") return SpinnerFrame();
    if (state == "done") return "✓";
    if (state == "error") return "✗";
    return "";   // waiting (its '!' is the attention mark) and idle
}

}  // namespace

namespace {

// " │ ", the separator rendered between adjacent tab cells so labels can
// never fuse into one run-together string.
constexpr int kSeparatorWidth = 3;  // NOLINT(readability-magic-numbers): the columns of " │ "
// The label of a tab whose session has no name yet.
constexpr std::string_view kUnnamedLabel = plugins::kUnnamedSessionLabel;

// Digits in a 1-based tab index, for the label prefix's width.
int DigitWidth(std::size_t n) { return static_cast<int>(std::to_string(n).size()); }

// The label of a shown member that has no name yet.
constexpr std::string_view kUnnamedMember = "run";
// " › ": between the unit's name and the shown member's.
constexpr std::string_view kShownSeparator = " \u203a ";
constexpr int kShownSeparatorWidth = 3;  // NOLINT(readability-magic-numbers): the columns of " › "

// One tab's label -- "<index> <unit>[ › <shown member>][ +<members>]", the
// names column-truncated (see utf8.hpp: codepoint-width, not byte length, so
// a CJK/emoji name isn't cut to a fraction of the visible characters an
// ASCII name of the same budget would get) -- with room reserved for the
// attention glyph, and its rendered width in display columns.
std::pair<std::string, int> LabelAndWidth(const plugins::TabActivity& tab, std::size_t index,
                                          std::size_t name_cap) {
    const std::string prefix = std::to_string(index) + " ";
    // The names are sessions' (a /rename, a titler's): a newline in one would
    // turn the one-row bar into two.
    // An unnamed session (before its first turn's naming lands) reads as
    // what it is, never as its raw id -- and so does a name of nothing but
    // control characters, which strip to nothing.
    std::string name = StripControlChars(tab.display_name);
    if (name.empty()) name = kUnnamedLabel;
    std::string label = prefix + TruncateUtf8Columns(name, name_cap);
    int width = DigitWidth(index) + 1 +
                std::min<int>(static_cast<int>(name_cap),
                              static_cast<int>(Utf8ColumnWidth(name)));
    // The member the chat shows, when it is not the unit's root: which chat
    // of the unit this is.
    // (A group's tab always shows one of its members.)
    std::string shown = StripControlChars(tab.selected_title);
    if (!shown.empty() || tab.unit_kind == "group") {
        if (shown.empty()) shown = kUnnamedMember;
        label += std::string(kShownSeparator) + TruncateUtf8Columns(shown, name_cap);
        width += kShownSeparatorWidth + std::min<int>(static_cast<int>(name_cap),
                                                      static_cast<int>(Utf8ColumnWidth(shown)));
    }
    // How many sessions the unit has besides its root: the tab is more than
    // the chat it shows.
    if (tab.members > 0) {
        const std::string count = " +" + std::to_string(tab.members);
        label += count;
        width += static_cast<int>(count.size());
    }
    if (tab.attention) {
        label += ' ';
        width += 2;  // the separating space plus the glyph itself
    }
    if (tab.unit_kind == "group") width += 2;   // the "⧉ " marker
    if (tab.watching) width += 2;               // the "◌ " marker
    // The state glyph, when this state has one: one display column plus a
    // separating space, approximated as a flat +2 rather than the glyph's
    // own (multi-byte, UTF-8) string length -- StateGlyph's glyphs are all
    // single-width, so byte length would OVERcount and reserve more room
    // than the glyph actually occupies.
    if (!StateGlyph(tab.state).empty()) width += 2;
    // One separator (" │ ", 3 columns) reserved per tab so adjacent labels
    // never fuse into one run-together string -- the actual separator is
    // only rendered BETWEEN visible cells (n-1 of them), so this slightly
    // over-reserves budget for the last visible tab; a cosmetic non-issue,
    // the same tolerance ComputeTabBarWindow's fixed marker width already
    // accepts.
    width += kSeparatorWidth;
    return {std::move(label), width};
}

ftxui::Element RenderTabCell(const plugins::TabActivity& tab, const std::string& label,
                             const Theme& theme) {
    using namespace ftxui;
    const bool active = tab.focused;

    Element content = text(label);
    content |= color(StateColor(tab.state, active, theme));
    // No `dim` for unfocused tabs: SGR dim is terminal-defined and unreadable
    // in practice. Focus reads from bold + the status_bar_bg fill below.
    if (active) content |= bold;

    const std::string glyph = StateGlyph(tab.state);
    if (!glyph.empty()) {
        content = hbox({text(glyph + " ") | color(StateColor(tab.state, active, theme)),
                        std::move(content)});
    }
    if (tab.attention) {
        // THE color-independent signal. Not a spinner, not a state word:
        // Waiting is the one state a human must act on.
        content = hbox({std::move(content), text("!") | color(theme.ColorFor("attention")) |
                                               bold});
    }
    // A run group's tab: its members are other runs (they close detached).
    if (tab.unit_kind == "group") content = hbox({text("\u29c9 ") | Muted(theme), std::move(content)});
    // Watched, not driven: another client runs it, and typing here takes
    // part.
    if (tab.watching) content = hbox({text("\u25cc ") | Muted(theme), std::move(content)});

    if (active) content |= bgcolor(theme.ColorFor("status_bar_bg"));
    return content;
}

}  // namespace

ftxui::Element Bar::Render(const plugins::TabBarModel& model, const Theme& theme,
                           plugins::TabBarHits& hits) const {
    using namespace ftxui;
    const auto& tabs = model.tabs;
    // One tab of one session: the bar would only repeat what the status bar
    // and the chat already say, for a whole row. It appears with the second
    // tab -- or with the first run in a unit, when it says which of the
    // unit's chats is shown and how many there are.
    if (tabs.empty()) return nullptr;
    // (A lone tab waiting on the user keeps its row: the '!' is the bar's
    // one obligation.)
    if (tabs.size() == 1 && tabs.front().members == 0 && tabs.front().selected_title.empty() &&
        tabs.front().unit_kind != "group" && !tabs.front().attention) {
        return nullptr;
    }

    std::vector<std::string> labels;
    std::vector<int> widths;
    labels.reserve(tabs.size());
    widths.reserve(tabs.size());
    // The name cap follows the room there is: a flat 16 columns cut names
    // short on a wide terminal with two tabs. An even share of the width
    // (less the label's own chrome), clamped -- the overflow window below
    // still handles "too many tabs" either way.
    // The floor never makes one cell wider than the terminal: its trailing
    // '!' was the part clipped.
    const int dimx = Terminal::Size().dimx;
    const int shares = std::max(static_cast<int>(tabs.size()), 1);
    const int per_tab = dimx / shares - kTabLabelChromeColumns;
    const int floor = std::clamp(dimx - kTabLabelChromeColumns, 1, kTabNameMinColumns);
    const auto name_cap = static_cast<std::size_t>(std::clamp(per_tab, floor, kTabNameMaxColumns));
    std::size_t focused_index = 0;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        auto [label, width] = LabelAndWidth(tabs[i], i + 1, name_cap);
        labels.push_back(std::move(label));
        widths.push_back(width);
        if (tabs[i].focused) focused_index = i;
    }

    // "«123 " / " 123»": digits plus the glyph plus a hair of breathing
    // room. Fixed rather than measured per-count -- a count wide enough to
    // overrun this by even one column is a TUI with 1000+ open tabs, an
    // extreme nobody hits in practice, and overrunning a text row by one
    // column is a cosmetic non-event, not a functional break.
    const auto window =
        ComputeTabBarWindow(widths, Terminal::Size().dimx, focused_index, kOverflowMarkerWidth);

    // A tab the window leaves out that waits on the user marks its side's
    // count with the '!': attention never scrolls out of view.
    const auto hidden_attention = [&](std::size_t from, std::size_t to) {
        return std::any_of(tabs.begin() + static_cast<std::ptrdiff_t>(from),
                           tabs.begin() + static_cast<std::ptrdiff_t>(to),
                           [](const plugins::TabActivity& tab) { return tab.attention; });
    };
    const auto attention_mark = [&](bool hidden) {
        return hidden ? text("!") | color(theme.ColorFor("attention")) | bold : text("");
    };
    Elements cells;
    if (window.hidden_before > 0) {
        cells.push_back(hbox({text("«" + std::to_string(window.hidden_before)) | Muted(theme),
                              attention_mark(hidden_attention(0, window.visible_start)),
                              text(" ")}));
    }
    for (std::size_t i = window.visible_start; i < window.visible_end; ++i) {
        if (!cells.empty()) cells.push_back(text(" │ ") | Muted(theme));  // never let labels fuse
        Element cell = RenderTabCell(tabs[i], labels[i], theme);
        auto box = std::make_shared<Box>();
        cell = std::move(cell) | reflect(*box);
        hits.cells.emplace_back(tabs[i].tab_id, std::move(box));
        cells.push_back(std::move(cell));
    }
    if (window.hidden_after > 0) {
        cells.push_back(hbox({text(" "), attention_mark(hidden_attention(window.visible_end,
                                                                          tabs.size())),
                              text(std::to_string(window.hidden_after) + "»") | Muted(theme)}));
    }
    return hbox(std::move(cells));
}

}  // namespace minimal::client::tab_bar
