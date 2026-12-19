#pragma once

// The tasks panel view: one toggleable Panel view with TWO surfaces over the
// shared feed's cache (checklist-view's panel shape) -- FOCUSED (the current
// tab's background tasks, running first) and SUMMARY (one line per open tab
// with tasks). Tab flips surfaces. Read-only: stopping a task is not offered
// yet (the server plugin has no such method).

#include <chrono>
#include <memory>
#include <string>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "policy.hpp"
#include "tasks_feed.hpp"

namespace minimal::tasks_view {

using minimal::client::Theme;

class TasksPanelView final : public plugins::View {
public:
    // `ui` may be null: running tasks' elapsed time then advances only on
    // frames something else causes.
    // `unavailable_after`: how long a session may stay unfetched before the
    // panel says the server is not answering (kUnavailableAfter).
    TasksPanelView(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
                   plugins::HostUi* ui,
                   std::chrono::milliseconds unavailable_after = kUnavailableAfter);

    const plugins::ViewSpec& spec() const override;
    ftxui::Component component() override;
    void OnTheme(const Theme& theme) override;

private:
    enum class Mode { Focused, Summary };

    ftxui::Color ColorFor(const char* role) const;
    ftxui::Element StateGlyph(const Task& task) const;
    ftxui::Element StaleMarker() const;
    ftxui::Element Unfetched(const std::string& session_id) const;
    ftxui::Element FocusedSurface(bool& any_running) const;
    ftxui::Element SummarySurface() const;
    ftxui::Element RenderBody() const;

    std::shared_ptr<TasksFeed> feed_;
    plugins::FocusProvider* focus_;
    plugins::HostUi* ui_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    Mode mode_ = Mode::Focused;
    std::chrono::milliseconds unavailable_after_;
    // The session last shown unfetched, and since when (Unfetched).
    mutable std::string unfetched_session_;
    mutable std::chrono::steady_clock::time_point unfetched_since_{};
    Theme theme_;
};

}  // namespace minimal::tasks_view
