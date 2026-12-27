#include "tasks_panel_view.hpp"

#include <utility>

#include <ftxui/component/event.hpp>

#include "policy.hpp"

namespace minimal::tasks_view {

TasksPanelView::TasksPanelView(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
                               plugins::HostUi* ui, std::chrono::milliseconds unavailable_after)
    : feed_(std::move(feed)), focus_(focus), ui_(ui),
      spec_{"tasks.panel", "tasks", plugins::ViewPlacement::Panel, "alt+r"},
      unavailable_after_(unavailable_after) {
    auto body = ftxui::Renderer([this] { return RenderBody(); });
    // Tab flips FOCUSED <-> SUMMARY; it reaches here only while the panel
    // holds focus. Every other event falls through.
    component_ = ftxui::CatchEvent(std::move(body), [this](const ftxui::Event& event) {
        if (event == ftxui::Event::Tab) {
            mode_ = mode_ == Mode::Focused ? Mode::Summary : Mode::Focused;
            return true;
        }
        return false;
    });
}

const plugins::ViewSpec& TasksPanelView::spec() const { return spec_; }

ftxui::Component TasksPanelView::component() { return component_; }

void TasksPanelView::OnTheme(const Theme& theme) { theme_ = theme; }

ftxui::Color TasksPanelView::ColorFor(const char* role) const { return theme_.ColorFor(role); }

ftxui::Element TasksPanelView::StateGlyph(const Task& task) const {
    using namespace ftxui;
    // Two cells each, so the columns after it line up whatever the state.
    switch (task.state) {
        case State::Running:
            // The accent: what is still going is what the eye looks for.
            return text("● ") | color(ColorFor("assistant_message")) | bold;
        case State::Completed:
            return text("✓ ") | color(ColorFor("muted"));
        case State::Failed:
        case State::TimedOut:
            return text("✗ ") | color(ColorFor("error"));
        case State::Killed:
            return text("✗ ") | color(ColorFor("muted"));
    }
    return text("  ");
}

// "fetching…" while a first answer may still come, then -- the server's
// tasks plugin disabled, say, or its stream failing -- that it is not
// answering: "fetching" forever could not be told from loading.
ftxui::Element TasksPanelView::Unfetched(const std::string& session_id) const {
    const auto now = std::chrono::steady_clock::now();
    if (session_id != unfetched_session_) {
        unfetched_session_ = session_id;
        unfetched_since_ = now;
    }
    if (now - unfetched_since_ < unavailable_after_) {
        // The switch to "not answering" is a change with no event behind
        // it: ask for the frame that shows it (checklist-view's rule).
        if (ui_ != nullptr) {
            ui_->RequestRedrawAfter(std::chrono::duration_cast<std::chrono::milliseconds>(
                unavailable_after_ - (now - unfetched_since_)));
        }
        return ftxui::text(" fetching…") | ftxui::color(ColorFor("system_message"));
    }
    return ftxui::paragraph(" no answer from the server's tasks plugin (is it enabled?)") |
           ftxui::color(ColorFor("error"));
}

ftxui::Element TasksPanelView::StaleMarker() const {
    return ftxui::text(" (stale; reconnecting)") | ftxui::color(ColorFor("error"));
}

ftxui::Element TasksPanelView::FocusedSurface(bool& any_running) const {
    using namespace ftxui;
    Elements rows;

    const std::string session_id = focus_->FocusedSessionId();
    if (session_id.empty()) {
        rows.push_back(text(" (no session in this tab)") | color(ColorFor("system_message")));
        return vbox(std::move(rows));
    }
    const TasksFeed::SessionSnapshot snapshot = feed_->Session(session_id);
    if (!snapshot.known) {
        rows.push_back(Unfetched(session_id));
        return vbox(std::move(rows));
    }
    if (snapshot.stale) rows.push_back(StaleMarker());
    if (snapshot.tasks.empty()) {
        rows.push_back(text(" (no background tasks)") | color(ColorFor("system_message")));
        return vbox(std::move(rows));
    }

    // Columns: state glyph, state + elapsed, tool, then the label (wrapped).
    for (const auto& task : snapshot.tasks) {
        if (task.state == State::Running) any_running = true;
        const std::string status = std::string(StateLabel(task.state)) + " " +
                                   FormatElapsed(task.elapsed_ms);
        rows.push_back(hbox({
            StateGlyph(task),
            text(status) | color(ColorFor("system_message")) | size(WIDTH, EQUAL, kStatusColumnWidth),
            text(task.tool) | color(ColorFor("syntax_function")) | size(WIDTH, EQUAL, kToolColumnWidth),
            paragraph(task.label),
        }));
    }
    const int running = CountRunning(snapshot.tasks);
    rows.push_back(text(" "));  // spacer
    rows.push_back(text(std::to_string(running) + " running, " +
                        std::to_string(static_cast<int>(snapshot.tasks.size()) - running) + " finished") |
                   color(ColorFor("system_message")));
    return vbox(std::move(rows));
}

ftxui::Element TasksPanelView::SummarySurface() const {
    using namespace ftxui;
    Elements rows;

    // Open tabs only, in the host's order; tabs without tasks are left out.
    const std::string focused_session = focus_->FocusedSessionId();
    bool stale = false;
    for (const auto& tab : focus_->Tabs()) {
        if (tab.session_id.empty()) continue;
        const auto snapshot = feed_->Session(tab.session_id);
        stale = stale || snapshot.stale;
        if (snapshot.tasks.empty()) continue;
        const int running = CountRunning(snapshot.tasks);
        const int finished = static_cast<int>(snapshot.tasks.size()) - running;
        auto line = hbox({
            text(tab.session_id == focused_session ? "▸ " : "  ") |
                color(ColorFor("border_focused")),
            text(tab.display_name.empty() ? std::string("new session") : tab.display_name) |
                color(ColorFor("assistant_message")),
        });
        if (running > 0) {
            line = hbox({std::move(line), text("  " + std::to_string(running) + " running") |
                                              color(ColorFor("assistant_message")) | bold});
        }
        if (finished > 0) {
            line = hbox({std::move(line), text("  " + std::to_string(finished) + " finished") |
                                              color(ColorFor("system_message"))});
        }
        rows.push_back(std::move(line));
    }
    if (rows.empty()) {
        rows.push_back(text(" (no open tabs with background tasks)") |
                       color(ColorFor("system_message")));
    }
    if (stale) rows.insert(rows.begin(), StaleMarker());
    return vbox(std::move(rows));
}

ftxui::Element TasksPanelView::RenderBody() const {
    using namespace ftxui;
    auto header = hbox({
        text(mode_ == Mode::Focused ? " background · this tab" : " background · all tabs") |
            color(ColorFor("syntax_function")),
        text(" (tab to switch)") | color(ColorFor("system_message")),
    });
    bool any_running = false;
    auto surface = mode_ == Mode::Focused ? FocusedSurface(any_running) : SummarySurface();
    // A running task's elapsed time changes with no event: ask for the next
    // frame while one is on screen (render runs only while the panel shows).
    if (any_running && ui_ != nullptr) {
        ui_->RequestRedrawAfter(kElapsedRedraw);
    }
    return vbox({std::move(header), std::move(surface) | vscroll_indicator | yframe | flex});
}

}  // namespace minimal::tasks_view
