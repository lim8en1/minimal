#pragma once

// The tasks list: what the panel and its finder show, on the SDK's list
// widget (sdk/list_model.hpp). The server's `list` answers a session's tasks
// whole (it does not page), and the feed holds them in memory, so the rows
// are paged here, behind the same ListDataSource contract a server-paged
// list uses.
//
// Two scopes, a drop-down: THIS TAB (the focused session's tasks, as the
// server orders them: running first) and ALL TABS (one row per open tab with
// tasks, unfolding to them -- lazy children). State chips filter both;
// the finder's text matches a task's label, tool or id. The list's state --
// the filters, what is unfolded, the cursor -- is remembered per session.

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "policy.hpp"
#include "tasks_feed.hpp"

namespace minimal::tasks_view {

using minimal::client::ListRow;
using minimal::client::Theme;

// The filters' ids and the actions that flip them (ViewSpec::actions).
inline constexpr char kStateFilter[] = "state";
inline constexpr char kRunningToggle[] = "running";
inline constexpr char kDoneToggle[] = "done";
inline constexpr char kFailedToggle[] = "failed";
inline constexpr char kScopeFilter[] = "scope";
inline constexpr char kScopeThisTab[] = "this";
inline constexpr char kScopeAllTabs[] = "all";
inline constexpr char kRunningAction[] = "tasks.panel.running";
inline constexpr char kDoneAction[] = "tasks.panel.done";
inline constexpr char kFailedAction[] = "tasks.panel.failed";
inline constexpr char kScopeAction[] = "tasks.panel.scope";

// The filters the list declares, and the panel's actions (the list.* ones
// and the filters' keys).
std::vector<client::ListFilter> TasksFilters();
std::vector<client::plugins::DeclaredAction> TasksActions();

// Whether `task` passes the state chips and the text.
bool TaskPasses(const Task& task, const client::ListFilterState& filter);

// What a row carries for the renderer.
struct TaskRowItem {
    enum class Kind { Task, Tab, Note };
    Kind kind = Kind::Task;
    std::string session_id;
    Task task;                  // Task
    std::string tab_name;       // Tab
    bool focused_tab = false;   // Tab: the tab the user is on
    int running = 0;            // Tab
    int finished = 0;           // Tab
    std::string note;           // Note
    const char* role = "system_message";   // Note: the theme role
};

class TasksSource final : public client::ListDataSource {
public:
    // `ui` may be null (no "not answering" redraw); `focus` must not.
    TasksSource(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
                plugins::HostUi* ui, std::chrono::milliseconds unavailable_after);

    std::optional<client::ListPage> Fetch(const client::ListPageRequest& request,
                                          std::string& error) override;
    // Moves whenever what the rows would show changed -- a push, a task's
    // elapsed second, the focused tab, the "fetching" turning into "not
    // answering" -- so the list refetches what it shows (all in memory).
    std::uint64_t Generation() const override;

    // This tab's "N running, M finished" ("" without tasks).
    std::string StatusLine() const;

private:
    std::vector<ListRow> ThisTabRows(const client::ListFilterState& filter) const;
    std::vector<ListRow> AllTabsRows(const client::ListFilterState& filter) const;
    std::vector<ListRow> TabTaskRows(const std::string& session_id,
                                     const client::ListFilterState& filter) const;
    // "fetching…" while a first answer may still come, then that the server
    // is not answering.
    ListRow Unfetched(const std::string& session_id) const;
    void AskForTheSwitch() const;
    void SettleWaits() const;
    std::string Fingerprint() const;

    std::shared_ptr<TasksFeed> feed_;
    plugins::FocusProvider* focus_;
    plugins::HostUi* ui_;
    std::chrono::milliseconds unavailable_after_;
    // The session last shown unfetched, and since when (Unfetched) -- each
    // unanswered session's wait is its own, so toggling between two never
    // restarts either's. An answer ends a session's wait; only open tabs'
    // are kept (SettleWaits, every frame).
    mutable std::string unfetched_session_;
    mutable std::chrono::steady_clock::time_point unfetched_since_{};
    mutable std::map<std::string, std::chrono::steady_clock::time_point> waiting_since_;
    mutable std::string fingerprint_;
    mutable std::uint64_t generation_ = 0;
};

// The panel's and the finder's shared list: one model, so the two show one
// state, and the row look both draw.
class TasksList {
public:
    TasksList(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
              plugins::HostUi* ui, plugins::HostActions* actions,
              std::chrono::milliseconds unavailable_after);

    const std::shared_ptr<client::ListModel>& model() const { return model_; }
    // The focused session's remembered state (the model's scope).
    void FollowFocus();
    // What the kit draws with; `theme` and `keys` outlive the component.
    plugins::ListViewSpec Spec(const Theme& theme, const plugins::ActionKeys* keys,
                               const std::string& title) const;
    // Enter on a row: in ALL TABS, its tab is focused.
    void OnSelect(const ListRow& row) const;

    ftxui::Element RenderRow(const ListRow& row, const Theme& theme) const;

private:
    std::shared_ptr<TasksSource> source_;
    std::shared_ptr<client::ListModel> model_;
    plugins::FocusProvider* focus_;
    plugins::HostUi* ui_;
    plugins::HostActions* actions_;
};

}  // namespace minimal::tasks_view
