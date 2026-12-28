#pragma once

// The tasks views, both on the SDK's list widget over one TasksList
// (tasks_list.hpp): the toggleable PANEL (navigation only: ↑/↓, ←/→ to fold
// a tab in "all tabs", the state chips and the scope by one key each, Tab +
// Space, or a click) and its FINDER, the modal `/` opens, where the text
// filter is typed. Read-only: stopping a task is not offered yet (the server
// plugin has no such method).

#include <chrono>
#include <memory>
#include <string>

#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/views.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "policy.hpp"
#include "tasks_feed.hpp"
#include "tasks_list.hpp"

namespace minimal::tasks_view {

using minimal::client::Theme;

// The seams both views draw and act through. `widgets` and `focus` must not
// be null; the rest may (a test): no keys = each action's default, no `ui`
// = no redraw asks and no finder, no `actions` = Enter changes no tab.
struct TasksViewSeams {
    plugins::FocusProvider* focus = nullptr;
    plugins::HostUi* ui = nullptr;
    plugins::WidgetKit* widgets = nullptr;
    const plugins::ActionKeys* keys = nullptr;
    plugins::HostActions* actions = nullptr;
};

inline constexpr char kPanelViewId[] = "tasks.panel";
inline constexpr char kFinderViewId[] = "tasks.find";

class TasksPanelView final : public plugins::View {
public:
    TasksPanelView(std::shared_ptr<TasksList> list, TasksViewSeams seams);

    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override;
    void OnTheme(const Theme& theme) override { theme_ = theme; }

private:
    std::shared_ptr<TasksList> list_;
    TasksViewSeams seams_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    Theme theme_;
};

class TasksFinderView final : public plugins::View {
public:
    TasksFinderView(std::shared_ptr<TasksList> list, TasksViewSeams seams);

    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override;
    void OnTheme(const Theme& theme) override { theme_ = theme; }

private:
    std::shared_ptr<TasksList> list_;
    TasksViewSeams seams_;
    plugins::ViewSpec spec_;
    ftxui::Component component_;
    Theme theme_;
};

}  // namespace minimal::tasks_view
