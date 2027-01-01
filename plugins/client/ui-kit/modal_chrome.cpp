#include "modal_chrome.hpp"

#include <algorithm>
#include <limits>
#include <utility>

#include <ftxui/screen/terminal.hpp>
#include "policy.hpp"

namespace minimal::client::ui_kit {

namespace {

// What the body may take before the pinned rows, the hint line and the
// window borders stop fitting on screen: without a cap the window ran past
// the terminal's bottom edge, and the hints -- the last row -- were exactly
// what got clipped. A tiny or unknown terminal degrades to the smallest
// budget that still leaves the hint line room.
int BodyHeightBudget() {
    const int dimy = ftxui::Terminal::Size().dimy;
    constexpr int kReserved = kModalFrameRows + kModalOverlaySlackRows;
    if (dimy > kReserved + kMinModalBodyRows) return dimy - kReserved;
    return std::max(dimy - kModalFrameRows, 1);
}

// One column of breathing room each side, in the BODY color: the window's
// attention tint is for the frame and the title -- the call to act -- not
// for every word inside it.
ftxui::Element Body(const Theme& theme, ftxui::Element content) {
    return ftxui::hbox({ftxui::text(" "), std::move(content) | ftxui::flex, ftxui::text(" ")}) |
           ftxui::color(theme.ColorFor("assistant_message"));
}

}  // namespace

int ModalInnerHeight(int preferred) {
    const int dimy = ftxui::Terminal::Size().dimy;
    const int fits = dimy - kModalBorderRows - kModalOverlaySlackRows;
    // The floor gives up the overlay's slack, never the window's border: a
    // terminal shorter than it used to get a window taller than the screen,
    // whose last rows (the hints, the bottom border) were clipped.
    const int floor =
        std::min(kMinModalBodyRows + kModalFrameRows, std::max(dimy - kModalBorderRows, 1));
    return std::max(std::min(preferred, fits), floor);
}

ftxui::Element ModalRule(const Theme& theme) {
    // Structure, not a call to act: the hairline role.
    return ftxui::separator() | ftxui::color(theme.ColorFor("border_unfocused"));
}

ftxui::Element ModalFrame(const Theme& theme, const std::string& title, ftxui::Elements rows,
                          ftxui::Elements pinned, const std::string& footer, ModalAccent accent,
                          int max_width) {
    using namespace ftxui;
    // The pinned rows (and their rule) come out of the scrolling budget, so
    // the frame as a whole still fits and the hints stay on screen -- as
    // many as they take, not the cap: a few pinned rows cost the body the
    // cap's worth.
    // On a short terminal the cap gives way too: the body keeps its minimum
    // and the hints their row (8 pinned rows clipped them under ~14 rows).
    Element pinned_block = vbox(std::move(pinned));
    pinned_block->ComputeRequirement();
    const int pinned_cap =
        std::clamp(BodyHeightBudget() - kMinModalBodyRows - 1, 1, kModalPinnedMaxRows);
    const int pinned_rows =
        pinned_block->requirement().min_y == 0
            ? 0
            : std::min(pinned_block->requirement().min_y, pinned_cap) + 1;
    // flex_shrink: the budget counts one footer row, and a footer that wraps
    // onto more takes them from here (the cap on the whole inside, below).
    Elements body{vbox(std::move(rows)) | yframe | vscroll_indicator |
                  size(HEIGHT, LESS_THAN, std::max(BodyHeightBudget() - pinned_rows, 1)) |
                  flex_shrink};
    if (pinned_rows > 0) {
        body.push_back(ModalRule(theme));
        body.push_back(std::move(pinned_block) | yframe |
                       size(HEIGHT, LESS_THAN, pinned_cap));
    }
    if (!footer.empty()) {
        body.push_back(ModalRule(theme));
        body.push_back(paragraph(footer) | Muted(theme));
    }
    return window(text(" " + title + " "),
                  Body(theme, vbox(std::move(body))) |
                      size(HEIGHT, LESS_THAN, ModalInnerHeight(std::numeric_limits<int>::max()))) |
           size(WIDTH, LESS_THAN, max_width) |
           color(theme.ColorFor(accent == ModalAccent::Attention ? "attention" : "border_focused"));
}

}  // namespace minimal::client::ui_kit
