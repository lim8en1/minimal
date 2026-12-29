#include "checklist_panel_view.hpp"

#include <algorithm>
#include <utility>

#include <ftxui/component/event.hpp>

#include "minimal/client/sdk/member_path.hpp"

namespace minimal::checklist_view {

using minimal::client::Theme;

ChecklistPanelView::ChecklistPanelView(std::shared_ptr<ChecklistFeed> feed,
                                       plugins::FocusProvider* focus, plugins::HostUi* ui,
                                       std::chrono::milliseconds unavailable_after)
    : feed_(std::move(feed)), focus_(focus), ui_(ui),
      // The side column: a short list read beside the chat, full height.
      spec_{"checklist.panel", "checklist", plugins::ViewPlacement::Side, "alt+l"},
      unavailable_after_(unavailable_after) {
    auto body = ftxui::Renderer([this] { return RenderBody(); });
    // Surface toggle: Tab flips FOCUSED <-> SUMMARY. The core's panel focus
    // routing means this handler runs only while the panel holds focus, so
    // the editor's Tab is never touched. Consumed here so it also cannot
    // cycle anything else; every other event falls through (this view is
    // read-only -- the model owns checklist mutations).
    component_ = ftxui::CatchEvent(std::move(body), [this](const ftxui::Event& event) {
        if (event == ftxui::Event::Tab) {
            mode_ = mode_ == Mode::Focused ? Mode::Summary : Mode::Focused;
            return true;
        }
        return false;
    });
}

const plugins::ViewSpec& ChecklistPanelView::spec() const { return spec_; }

ftxui::Component ChecklistPanelView::component() { return component_; }

void ChecklistPanelView::OnTheme(const Theme& theme) { theme_ = theme; }

ftxui::Color ChecklistPanelView::ColorFor(const char* role) const {
    return theme_.ColorFor(role);
}

ftxui::Element ChecklistPanelView::StatusGlyph(const Item& item) const {
    using namespace ftxui;
    // Every glyph is 4 cells wide, so item text lines up whatever the status.
    switch (item.status) {
        case Status::Completed:
            return hbox({text("[x]") | color(ColorFor("muted")), text(" ")});
        case Status::InProgress:
            // The active marker gets the accent: it is what "what's running
            // right now" wants the eye to find.
            return hbox({text(" → ") | color(ColorFor("assistant_message")) | bold, text(" ")});
        case Status::Pending:
            return hbox({text("[ ]"), text(" ")});
    }
    return text("    ");
}

// "fetching…" while a first answer may still come, then -- the server's
// checklist plugin disabled, say, or its stream failing -- that it is not
// answering: "fetching" forever could not be told from loading.
ftxui::Element ChecklistPanelView::Unfetched(const std::string& session_id) const {
    const auto now = std::chrono::steady_clock::now();
    const auto since = waiting_since_.try_emplace(session_id, now).first->second;
    if (now - since < unavailable_after_) {
        // The switch to "not answering" is a change with no event behind
        // it: ask for the frame that shows it, or an idle screen read
        // "fetching…" until something else redrew.
        if (ui_ != nullptr) {
            // Rounded up: a frame a moment early would still say
            // "fetching…" and ask again, at 0 ms.
            ui_->RequestRedrawAfter(std::chrono::ceil<std::chrono::milliseconds>(
                unavailable_after_ - (now - since)));
        }
        return ftxui::text(" fetching…") | ftxui::color(ColorFor("system_message"));
    }
    return ftxui::paragraph(" no answer from the server's checklist plugin (is it enabled?)") |
           ftxui::color(ColorFor("error"));
}

void ChecklistPanelView::SettleWaits() const {
    if (waiting_since_.empty()) return;
    const auto tabs = focus_->Tabs();
    const std::string focused = focus_->FocusedSessionId();
    const auto open = [&tabs, &focused](const std::string& session_id) {
        return session_id == focused ||
               std::any_of(tabs.begin(), tabs.end(), [&session_id](const plugins::TabInfo& tab) {
                   return tab.session_id == session_id;
               });
    };
    std::erase_if(waiting_since_, [this, &open](const auto& entry) {
        return !open(entry.first) || feed_->Session(entry.first).known;
    });
}

ftxui::Element ChecklistPanelView::StaleMarker() const {
    return ftxui::text(" (stale; reconnecting)") | ftxui::color(ColorFor("error"));
}

ftxui::Element ChecklistPanelView::FocusedSurface() const {
    using namespace ftxui;
    Elements rows;

    const std::string session_id = focus_->FocusedSessionId();
    if (session_id.empty()) {
        rows.push_back(text(" (no session in this tab)") | color(ColorFor("system_message")));
        return vbox(std::move(rows));
    }
    const ChecklistFeed::SessionSnapshot snapshot = feed_->Session(session_id);
    if (!snapshot.known) {
        rows.push_back(Unfetched(session_id));
        return vbox(std::move(rows));
    }
    if (snapshot.stale) rows.push_back(StaleMarker());
    if (snapshot.items.empty()) {
        rows.push_back(text(" (no tasks)") | color(ColorFor("system_message")));
        return vbox(std::move(rows));
    }

    // The first in-progress item takes the frame's focus, so a list taller
    // than the panel scrolls to what is running now.
    bool focused_row = false;
    for (const auto& item : snapshot.items) {
        auto row = hbox({StatusGlyph(item), paragraph(item.text) | flex});
        if (!focused_row && item.status == Status::InProgress) {
            row = row | focus;
            focused_row = true;
        }
        rows.push_back(std::move(row));
    }
    const Counts counts = CountOf(snapshot.items);
    rows.push_back(text(" "));  // spacer
    rows.push_back(text(std::to_string(counts.done) + "/" + std::to_string(counts.total) +
                        " done") | color(ColorFor("system_message")));
    return vbox(std::move(rows));
}

ftxui::Element ChecklistPanelView::SummarySurface() const {
    using namespace ftxui;
    Elements rows;

    // Open tabs only, in the host's own order (focused first): the summary
    // is per-TAB, the thing the user can act on -- a session whose tab is
    // closed has no surface to jump to. Tabs with no tasks (or none known
    // yet) are left out: "no tasks" is not "0/0". This view registers ONLY
    // when the context carried a FocusProvider, so focus_ is live here.
    const std::string focused_session = focus_->FocusedSessionId();
    bool stale = false;
    for (const auto& tab : focus_->Tabs()) {
        if (tab.session_id.empty()) continue;  // sessionless: no tasks possible
        const auto snapshot = feed_->Session(tab.session_id);
        if (snapshot.items.empty()) continue;
        // Only the figures shown can be stale: an empty tab draws none.
        stale = stale || snapshot.stale;
        const Counts counts = CountOf(snapshot.items);
        Elements cells{
            text(tab.session_id == focused_session ? "▸ " : "  ") |
                color(ColorFor("border_focused")),
            // The name gives way first in the narrow side column: the counts
            // are the line's point.
            text(tab.display_name.empty() ? std::string(plugins::kUnnamedSessionLabel)
                                          : tab.display_name) |
                color(ColorFor("assistant_message")) | flex_shrink,
            text("  " + std::to_string(counts.done) + "/" + std::to_string(counts.total)) |
                color(ColorFor("system_message")),
        };
        if (counts.active > 0) {
            cells.push_back(text("  " + std::to_string(counts.active) + " active") |
                            color(ColorFor("assistant_message")));
        }
        rows.push_back(hbox(std::move(cells)));
    }
    if (rows.empty()) {
        rows.push_back(text(" (no open tabs with tasks)") | color(ColorFor("system_message")));
    }
    if (stale) rows.insert(rows.begin(), StaleMarker());
    return vbox(std::move(rows));
}

ftxui::Element ChecklistPanelView::RenderBody() const {
    using namespace ftxui;
    // The mode hint rides the top, outside the scrolled frame: which surface
    // is showing, and the key that flips it (the panel receives events only
    // while focused). Short enough for the side column's 30 inner columns;
    // the title strip above already says "checklist".
    auto header = hbox({
        text(mode_ == Mode::Focused ? " this tab" : " all tabs") |
            color(ColorFor("syntax_function")),
        text(" (tab switches)") | color(ColorFor("system_message")) | flex_shrink,
    });
    SettleWaits();
    auto surface = mode_ == Mode::Focused ? FocusedSurface() : SummarySurface();
    return vbox({std::move(header), std::move(surface) | vscroll_indicator | yframe | flex});
}

}  // namespace minimal::checklist_view
