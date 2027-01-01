#include "checklist_panel_view.hpp"

#include <algorithm>
#include <utility>

#include <ftxui/component/event.hpp>

#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/member_path.hpp"

namespace minimal::checklist_view {

using minimal::client::Theme;

namespace {

constexpr std::string_view kSurfaceAction = "checklist.panel.surface";

// The list widget's scroll keys, declared as every list view declares them
// (one rebinding moves them everywhere), and the panel's own surface key.
std::vector<plugins::DeclaredAction> PanelActions() {
    std::vector<plugins::DeclaredAction> actions{
        {std::string(kSurfaceAction), "tab", "checklist: this tab / all tabs"}};
    for (auto& action : minimal::client::ListActions()) {
        if (action.id == minimal::client::kListUp || action.id == minimal::client::kListDown ||
            action.id == minimal::client::kListPageUp ||
            action.id == minimal::client::kListPageDown ||
            action.id == minimal::client::kListFirst || action.id == minimal::client::kListLast) {
            actions.push_back(std::move(action));
        }
    }
    return actions;
}

}  // namespace

ChecklistPanelView::ChecklistPanelView(std::shared_ptr<ChecklistFeed> feed,
                                       plugins::FocusProvider* focus, plugins::HostUi* ui,
                                       std::chrono::milliseconds unavailable_after,
                                       const plugins::ActionKeys* keys)
    : feed_(std::move(feed)), focus_(focus), ui_(ui), keys_(keys),
      // The side column: a short list read beside the chat, full height.
      spec_{"checklist.panel", "checklist", plugins::ViewPlacement::Side, "alt+l", "",
            PanelActions()},
      unavailable_after_(unavailable_after) {
    auto body = ftxui::Renderer([this] { return RenderBody(); });
    // The core's panel focus routing means this handler runs only while the
    // panel holds focus, so the editor's keys are never touched. Every other
    // event falls through (this view is read-only -- the model owns
    // checklist mutations).
    component_ = ftxui::CatchEvent(std::move(body),
                                   [this](const ftxui::Event& event) { return OnEvent(event); });
}

bool ChecklistPanelView::Is(std::string_view action, const ftxui::Event& event) const {
    if (keys_ != nullptr) return keys_->Matches(action, event);
    for (const auto& declared : spec_.actions) {
        if (declared.id != action) continue;
        for (const auto& key : minimal::client::ParseKeySpec(declared.default_key)) {
            if (key == event) return true;
        }
    }
    return false;
}

bool ChecklistPanelView::OnEvent(const ftxui::Event& event) {
    // Surface toggle: FOCUSED <-> SUMMARY, each from its top (or its item in
    // progress).
    if (Is(kSurfaceAction, event)) {
        mode_ = mode_ == Mode::Focused ? Mode::Summary : Mode::Focused;
        scroll_.reset();
        return true;
    }
    // Scrolling: from where the panel shows (the item in progress, when it
    // followed one), by a row or a page; Home goes back to following.
    const int last = std::max(0, row_count_ - 1);
    const int at = scroll_.value_or(std::max(0, follow_row_));
    if (Is(minimal::client::kListFirst, event)) {
        scroll_.reset();
    } else if (Is(minimal::client::kListLast, event)) {
        scroll_ = last;
    } else if (Is(minimal::client::kListUp, event)) {
        scroll_ = std::max(0, at - 1);
    } else if (Is(minimal::client::kListDown, event)) {
        scroll_ = std::min(last, at + 1);
    } else if (Is(minimal::client::kListPageUp, event)) {
        scroll_ = std::max(0, at - kPanelPageRows);
    } else if (Is(minimal::client::kListPageDown, event)) {
        scroll_ = std::min(last, at + kPanelPageRows);
    } else {
        return false;
    }
    return true;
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

ChecklistPanelView::Surface ChecklistPanelView::FocusedSurface() const {
    using namespace ftxui;
    Surface surface;
    Elements& rows = surface.rows;

    const std::string session_id = focus_->FocusedSessionId();
    if (session_id.empty()) {
        rows.push_back(text(" (no session in this tab)") | color(ColorFor("system_message")));
        return surface;
    }
    const ChecklistFeed::SessionSnapshot snapshot = feed_->Session(session_id);
    if (!snapshot.known) {
        rows.push_back(Unfetched(session_id));
        return surface;
    }
    // Pinned above the rows: a list scrolled to its item in progress kept
    // the warning out of view.
    if (snapshot.stale) surface.head.push_back(StaleMarker());
    if (snapshot.items.empty()) {
        rows.push_back(text(" (no tasks)") | color(ColorFor("system_message")));
        return surface;
    }

    // The first in-progress item takes the frame's focus (RenderBody), so a
    // list taller than the panel scrolls to what is running now.
    for (const auto& item : snapshot.items) {
        if (surface.follow < 0 && item.status == Status::InProgress) {
            surface.follow = static_cast<int>(rows.size());
        }
        rows.push_back(hbox({StatusGlyph(item), paragraph(item.text) | flex}));
    }
    const Counts counts = CountOf(snapshot.items);
    surface.foot.push_back(text(" "));  // spacer
    surface.foot.push_back(text(std::to_string(counts.done) + "/" + std::to_string(counts.total) +
                                " done") |
                           color(ColorFor("system_message")));
    return surface;
}

ChecklistPanelView::Surface ChecklistPanelView::SummarySurface() const {
    using namespace ftxui;
    Surface surface;
    Elements& rows = surface.rows;

    // Open tabs only, in the host's own order (focused first): the summary
    // is per-TAB, the thing the user can act on -- a session whose tab is
    // closed has no surface to jump to. Tabs with no tasks (or none known
    // yet) are left out: "no tasks" is not "0/0". This view registers ONLY
    // when the context carried a FocusProvider, so focus_ is live here.
    const std::string focused_session = focus_->FocusedSessionId();
    bool stale = false;
    std::string unanswered;   // the first tab with no answer yet
    for (const auto& tab : focus_->Tabs()) {
        if (tab.session_id.empty()) continue;  // sessionless: no tasks possible
        const auto snapshot = feed_->Session(tab.session_id);
        if (!snapshot.known && unanswered.empty()) unanswered = tab.session_id;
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
    // "No tabs with tasks" only once every tab answered: until then (or
    // with the server's plugin not answering) it is not known.
    if (rows.empty()) {
        rows.push_back(!unanswered.empty()
                           ? Unfetched(unanswered)
                           : text(" (no open tabs with tasks)") | color(ColorFor("system_message")));
    }
    if (stale) surface.head.push_back(StaleMarker());
    return surface;
}

ftxui::Element ChecklistPanelView::RenderBody() const {
    using namespace ftxui;
    // The mode hint rides the top, outside the scrolled frame: which surface
    // is showing, and the key that flips it (the panel receives events only
    // while focused). Short enough for the side column's 30 inner columns;
    // the title strip above already says "checklist".
    const std::string surface_key =
        keys_ != nullptr ? keys_->KeyFor(kSurfaceAction) : std::string("tab");
    auto header = hbox({
        text(mode_ == Mode::Focused ? " this tab" : " all tabs") |
            color(ColorFor("syntax_function")),
        // The bound key's name: the action is rebindable (unbound: no hint).
        text(surface_key.empty() ? std::string() : " (" + surface_key + " switches)") |
            color(ColorFor("system_message")) | flex_shrink,
    });
    SettleWaits();
    Surface surface = mode_ == Mode::Focused ? FocusedSurface() : SummarySurface();
    row_count_ = static_cast<int>(surface.rows.size());
    follow_row_ = surface.follow;
    Elements rows;
    if (scroll_) {
        // Scrolled: from that row down, the rows above counted, and no row
        // pulling the frame to the item in progress.
        const int first = std::clamp(*scroll_, 0, std::max(0, row_count_ - 1));
        scroll_ = first;
        if (first > 0) {
            rows.push_back(text(" ↑ " + std::to_string(first) + " above") |
                           color(ColorFor("system_message")));
        }
        for (int i = first; i < row_count_; ++i) {
            rows.push_back(std::move(surface.rows[static_cast<std::size_t>(i)]));
        }
        if (!rows.empty()) rows.front() |= focus;
    } else {
        rows = std::move(surface.rows);
        if (surface.follow >= 0) rows[static_cast<std::size_t>(surface.follow)] |= focus;
    }
    // The banner sits above the rows, in view once they scroll (the first
    // shown row takes the focus). The host frames the panel's whole body,
    // so a long list still pushes the footer below the fold.
    Elements column{std::move(header)};
    for (auto& element : surface.head) column.push_back(std::move(element));
    column.push_back(vbox(std::move(rows)) | vscroll_indicator | yframe | yflex_shrink);
    for (auto& element : surface.foot) column.push_back(std::move(element));
    column.push_back(filler());
    return vbox(std::move(column));
}

}  // namespace minimal::checklist_view
