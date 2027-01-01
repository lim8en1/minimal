#include "tasks_list.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <string_view>
#include <utility>

#include "minimal/client/sdk/member_path.hpp"
#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/utf8.hpp"

namespace minimal::tasks_view {

namespace {

using client::ListFilter;
using client::ListFilterKind;
using client::ListFilterState;

// One row's worth of a tool's text: a newline or tab is a space, other
// controls are dropped.
std::string OneLine(std::string text) {
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\t'; }, ' ');
    return client::StripControlChars(text);
}

ListRow MakeRow(std::string id, TaskRowItem item, bool has_children = false,
                bool selectable = true) {
    ListRow row;
    row.id = std::move(id);
    row.has_children = has_children;
    row.selectable = selectable;
    row.item = std::make_shared<const TaskRowItem>(std::move(item));
    return row;
}

ListRow Note(const std::string& id, std::string text, const char* role) {
    TaskRowItem item;
    item.kind = TaskRowItem::Kind::Note;
    item.note = std::move(text);
    item.role = role;
    return MakeRow("note:" + id, std::move(item), false, /*selectable=*/false);
}

const char* ToggleOf(State state) {
    switch (state) {
        case State::Running:
            return kRunningToggle;
        case State::Completed:
            return kDoneToggle;
        case State::Failed:
        case State::TimedOut:
        case State::Killed:
            return kFailedToggle;
    }
    return kRunningToggle;
}

}  // namespace

std::vector<ListFilter> TasksFilters() {
    ListFilter text;
    text.kind = ListFilterKind::Text;
    text.id = "text";
    ListFilter states;
    states.kind = ListFilterKind::Toggles;
    states.id = kStateFilter;   // no label: the chips say what they are
    states.toggles = {{kRunningToggle, "running", kRunningAction},
                      {kDoneToggle, "done", kDoneAction},
                      {kFailedToggle, "failed", kFailedAction}};
    ListFilter scope;
    scope.kind = ListFilterKind::Choice;
    scope.id = kScopeFilter;
    scope.label = "scope";
    scope.choices = {{kScopeThisTab, "this tab"}, {kScopeAllTabs, "all tabs"}};
    scope.action = kScopeAction;
    return {std::move(scope), std::move(states), std::move(text)};
}

std::vector<client::plugins::DeclaredAction> TasksActions() {
    auto actions = client::ListActions();
    // ctrl+letters: one key each in the panel and in its finder alike (the
    // finder's text takes the printable ones); none is the prompt's, which
    // is not listening while the panel has the keyboard.
    actions.push_back({kRunningAction, "ctrl+r", "tasks: show / hide running tasks"});
    actions.push_back({kDoneAction, "ctrl+d", "tasks: show / hide finished tasks"});
    actions.push_back({kFailedAction, "ctrl+f", "tasks: show / hide failed tasks"});
    actions.push_back({kScopeAction, "ctrl+a", "tasks: this tab / all tabs"});
    return actions;
}

bool TaskPasses(const Task& task, const ListFilterState& filter) {
    if (!filter.IsOn(ToggleOf(task.state))) return false;
    return client::MatchesFilter(client::ToLower(filter.text), {task.label, task.tool, task.id});
}

// --- the source ---

TasksSource::TasksSource(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
                         plugins::HostUi* ui, std::chrono::milliseconds unavailable_after)
    : feed_(std::move(feed)), focus_(focus), ui_(ui), unavailable_after_(unavailable_after) {}

ListRow TasksSource::Unfetched(const std::string& session_id) const {
    const auto now = std::chrono::steady_clock::now();
    if (session_id != unfetched_session_ || !waiting_since_.contains(session_id)) {
        unfetched_session_ = session_id;
        unfetched_since_ = waiting_since_.try_emplace(session_id, now).first->second;
    }
    if (now - unfetched_since_ < unavailable_after_) {
        AskForTheSwitch();
        return Note("fetching", "fetching…", "system_message");
    }
    return Note("unavailable", "no answer from the server's tasks plugin (is it enabled?)",
                "error");
}

void TasksSource::SettleWaits() const {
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
    if (!waiting_since_.contains(unfetched_session_)) unfetched_session_.clear();
}

void TasksSource::AskForTheSwitch() const {
    // The switch from "fetching" to "not answering" is a change with no
    // event behind it: ask for the frame that shows it (checklist-view's
    // rule) -- rounded up, so that frame is not a moment early -- and again
    // on every frame until it comes (Generation), since the host keeps one
    // deadline and an earlier ask can take this one's place.
    if (ui_ == nullptr || unfetched_session_.empty()) return;
    const auto left = unavailable_after_ - (std::chrono::steady_clock::now() - unfetched_since_);
    if (left > std::chrono::steady_clock::duration::zero()) {
        ui_->RequestRedrawAfter(std::chrono::ceil<std::chrono::milliseconds>(left));
    }
}

std::vector<ListRow> TasksSource::TabTaskRows(const std::string& session_id,
                                              const ListFilterState& filter) const {
    std::vector<ListRow> rows;
    for (auto& task : feed_->Session(session_id).tasks) {
        if (!TaskPasses(task, filter)) continue;
        TaskRowItem item;
        item.kind = TaskRowItem::Kind::Task;
        item.session_id = session_id;
        item.task = task;
        // The tool is part of the key: the server lets two tools use the
        // same task id in one session.
        rows.push_back(
            MakeRow("task:" + session_id + ":" + task.tool + ":" + task.id, std::move(item)));
    }
    return rows;
}

std::vector<ListRow> TasksSource::ThisTabRows(const ListFilterState& filter) const {
    std::vector<ListRow> rows;
    const std::string session_id = focus_->FocusedSessionId();
    if (session_id.empty()) {
        rows.push_back(Note("no-session", "(no session in this tab)", "system_message"));
        return rows;
    }
    const TasksFeed::SessionSnapshot snapshot = feed_->Session(session_id);
    if (!snapshot.known) {
        rows.push_back(Unfetched(session_id));
        return rows;
    }
    // Known now: a later "unknown" for it is a fresh wait, not an old one.
    if (unfetched_session_ == session_id) unfetched_session_.clear();
    waiting_since_.erase(session_id);
    if (snapshot.stale) rows.push_back(Note("stale", "(stale; reconnecting)", "error"));
    if (snapshot.tasks.empty()) {
        rows.push_back(Note("none", "(no background tasks)", "system_message"));
        return rows;
    }
    auto tasks = TabTaskRows(session_id, filter);
    if (tasks.empty()) {
        rows.push_back(Note("filtered", "(no task matches the filters)", "system_message"));
    }
    for (auto& row : tasks) rows.push_back(std::move(row));
    return rows;
}

std::vector<ListRow> TasksSource::AllTabsRows(const ListFilterState& filter) const {
    // Open tabs only, in the host's order; tabs without a passing task are
    // left out.
    std::vector<ListRow> rows;
    const std::string focused = focus_->FocusedSessionId();
    bool stale = false;
    bool filtered = false;   // a tab had tasks, and the filters hid them all
    std::string unknown;     // an open tab with no answer yet
    std::vector<std::string> listed;   // two tabs may show one session: one row
    for (const auto& tab : focus_->Tabs()) {
        if (tab.session_id.empty()) continue;
        if (std::find(listed.begin(), listed.end(), tab.session_id) != listed.end()) continue;
        listed.push_back(tab.session_id);
        const auto snapshot = feed_->Session(tab.session_id);
        if (!snapshot.known) {
            if (unknown.empty()) unknown = tab.session_id;
            continue;
        }
        waiting_since_.erase(tab.session_id);
        if (unfetched_session_ == tab.session_id) unfetched_session_.clear();
        stale = stale || snapshot.stale;
        int passing = 0;
        TaskRowItem item;
        item.kind = TaskRowItem::Kind::Tab;
        item.session_id = tab.session_id;
        std::string name = OneLine(tab.display_name);
        item.tab_name = name.find_first_not_of(' ') == std::string::npos
                            ? std::string(plugins::kUnnamedSessionLabel)
                            : std::move(name);
        item.focused_tab = tab.session_id == focused;
        for (const auto& task : snapshot.tasks) {
            if (!TaskPasses(task, filter)) continue;
            ++passing;
            if (task.state == State::Running) {
                ++item.running;
            } else {
                ++item.finished;
            }
        }
        if (passing == 0) {
            filtered = filtered || !snapshot.tasks.empty();
            continue;
        }
        rows.push_back(MakeRow("tab:" + tab.session_id, std::move(item), /*has_children=*/true));
    }
    if (rows.empty()) {
        // "No tabs with tasks" is a claim only answers make: with one still
        // out, the list says it is fetching (or that nothing answers).
        rows.push_back(filtered ? Note("filtered", "(no task matches the filters)", "system_message")
                       : !unknown.empty()
                           ? Unfetched(unknown)
                           : Note("no-tabs", "(no open tabs with background tasks)",
                                  "system_message"));
    }
    if (stale) rows.insert(rows.begin(), Note("stale", "(stale; reconnecting)", "error"));
    return rows;
}

std::optional<client::ListPage> TasksSource::Fetch(const client::ListPageRequest& request,
                                                   std::string& error) {
    (void)error;
    std::vector<ListRow> rows;
    constexpr std::string_view kTabPrefix = "tab:";
    if (request.parent_id.empty()) {
        rows = request.filter.ChoiceOf(kScopeFilter) == kScopeAllTabs ? AllTabsRows(request.filter)
                                                                      : ThisTabRows(request.filter);
    } else if (request.parent_id.rfind(kTabPrefix, 0) == 0) {
        rows = TabTaskRows(request.parent_id.substr(kTabPrefix.size()), request.filter);
    }
    return client::PageLocally(std::move(rows), request.cursor, request.limit);
}

std::string TasksSource::Fingerprint() const {
    // What the rows show, cheaply: the focused session, each open tab's
    // tasks by id, state and elapsed second, whether each is known or stale.
    std::string print = focus_->FocusedSessionId();
    const auto add_session = [&](const std::string& session_id) {
        const auto snapshot = feed_->Session(session_id);
        print += '|';
        print += session_id;
        print += snapshot.known ? 'k' : 'u';
        print += snapshot.stale ? 's' : 'f';
        // Text fields length-prefixed: no id, tool or label can run into
        // the next field (a row draws its tool and label too).
        const auto add_text = [&print](const std::string& text) {
            print += std::to_string(text.size());
            print += ':';
            print += text;
        };
        for (const auto& task : snapshot.tasks) {
            add_text(task.id);
            add_text(task.tool);
            add_text(task.label);
            print += static_cast<char>('0' + static_cast<int>(task.state));
            print += std::to_string(std::chrono::duration_cast<std::chrono::seconds>(
                                        std::chrono::milliseconds(task.elapsed_ms))
                                        .count());
            print += ',';
        }
    };
    for (const auto& tab : focus_->Tabs()) {
        if (!tab.session_id.empty()) add_session(tab.session_id);
        print += tab.display_name;
    }
    // The "fetching" note turns into "not answering" with time alone.
    if (!unfetched_session_.empty() &&
        std::chrono::steady_clock::now() - unfetched_since_ >= unavailable_after_) {
        print += "|expired";
    }
    return print;
}

std::uint64_t TasksSource::Generation() const {
    // Asked every frame: ends the waits that are over (a closed tab's, an
    // answered session's, focused or not), and keeps the "not answering"
    // frame asked for while "fetching" shows.
    SettleWaits();
    AskForTheSwitch();
    std::string print = Fingerprint();
    if (print != fingerprint_) {
        fingerprint_ = std::move(print);
        ++generation_;
    }
    return generation_;
}

std::string TasksSource::StatusLine() const {
    const std::string session_id = focus_->FocusedSessionId();
    if (session_id.empty()) return {};
    const auto snapshot = feed_->Session(session_id);
    if (snapshot.tasks.empty()) return {};
    const int running = CountRunning(snapshot.tasks);
    return std::to_string(running) + " running, " +
           std::to_string(static_cast<int>(snapshot.tasks.size()) - running) + " finished";
}

// --- the shared list ---

TasksList::TasksList(std::shared_ptr<TasksFeed> feed, plugins::FocusProvider* focus,
                     plugins::HostUi* ui, plugins::HostActions* actions,
                     std::chrono::milliseconds unavailable_after)
    : source_(std::make_shared<TasksSource>(std::move(feed), focus, ui, unavailable_after)),
      focus_(focus), ui_(ui), actions_(actions) {
    client::ListModel::Options options;
    options.filters = TasksFilters();
    // No post: the rows are in memory, so a page is answered inline.
    model_ = std::make_shared<client::ListModel>(source_, std::move(options));
}

void TasksList::FollowFocus() { model_->SetScope(focus_->FocusedSessionId()); }

plugins::ListViewSpec TasksList::Spec(const Theme& theme, const plugins::ActionKeys* keys,
                                      const std::string& title) const {
    plugins::ListViewSpec spec;
    spec.title = title;
    // The source says what an empty list means (no session, fetching, no
    // tasks); this is only the kit's fallback.
    spec.empty_message = "(nothing to show)";
    const Theme* theme_ptr = &theme;
    spec.render_row = [this, theme_ptr](const ListRow& row, const plugins::ListRowContext&) {
        return RenderRow(row, *theme_ptr);
    };
    spec.status_line = [source = source_, model = model_] {
        if (model->Filter().ChoiceOf(kScopeFilter) == kScopeAllTabs) return std::string();
        return source->StatusLine();
    };
    spec.keys = keys;
    spec.ui = ui_;
    return spec;
}

void TasksList::OnSelect(const ListRow& row) const {
    const auto* item = client::ListItem<TaskRowItem>(row);
    if (item == nullptr || item->kind == TaskRowItem::Kind::Note || actions_ == nullptr) return;
    // The tab it runs in (already focused in THIS TAB: nothing changes).
    if (item->session_id != focus_->FocusedSessionId()) {
        actions_->OpenSession(item->session_id, /*is_live=*/true);
        // The chosen task keeps the cursor there: following the focus to
        // that tab restores the tab's own list memory, which dropped it.
        if (item->kind == TaskRowItem::Kind::Task) {
            model_->SetScope(item->session_id);
            model_->SelectId(row.id);
        }
    }
}

ftxui::Element TasksList::RenderRow(const ListRow& row, const Theme& theme) const {
    using namespace ftxui;
    const auto* item = client::ListItem<TaskRowItem>(row);
    if (item == nullptr) return text(row.id);
    if (item->kind == TaskRowItem::Kind::Note) {
        return text(item->note) | color(theme.ColorFor(item->role));
    }
    if (item->kind == TaskRowItem::Kind::Tab) {
        // The name gives way first: a long one pushed the counts off the panel.
        Elements parts{text(item->tab_name) | color(theme.ColorFor("assistant_message")) |
                       flex_shrink};
        if (item->focused_tab) parts.push_back(text(" (this tab)") | Muted(theme));
        if (item->running > 0) {
            parts.push_back(text("  " + std::to_string(item->running) + " running") |
                            color(theme.ColorFor("assistant_message")) | bold);
        }
        if (item->finished > 0) {
            parts.push_back(text("  " + std::to_string(item->finished) + " finished") |
                            color(theme.ColorFor("system_message")));
        }
        return hbox(std::move(parts));
    }
    const Task& task = item->task;
    // A running task's elapsed time changes with no event: ask for the next
    // frame while one is on screen (render runs only while it shows).
    if (task.state == State::Running && ui_ != nullptr) ui_->RequestRedrawAfter(kElapsedRedraw);
    // Two cells for the glyph, so the columns after it line up whatever the
    // state.
    Element glyph;
    switch (task.state) {
        case State::Running:
            // The accent: what is still going is what the eye looks for.
            glyph = text("● ") | color(theme.ColorFor("assistant_message")) | bold;
            break;
        case State::Completed:
            glyph = text("✓ ") | color(theme.ColorFor("muted"));
            break;
        case State::Failed:
        case State::TimedOut:
            glyph = text("✗ ") | color(theme.ColorFor("error"));
            break;
        case State::Killed:
            glyph = text("✗ ") | color(theme.ColorFor("muted"));
            break;
    }
    const std::string status = std::string(StateLabel(task.state)) + " " +
                               FormatElapsed(task.elapsed_ms);
    return hbox({
        std::move(glyph),
        text(status) | color(theme.ColorFor("system_message")) |
            size(WIDTH, EQUAL, kStatusColumnWidth),
        text(task.tool) | color(theme.ColorFor("syntax_function")) |
            size(WIDTH, EQUAL, kToolColumnWidth),
        // A task's label is the tool's (a bash command): one row, whatever
        // newlines or tabs it carries.
        text(OneLine(task.label)) | flex_shrink,
    });
}

}  // namespace minimal::tasks_view
