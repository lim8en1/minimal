#include "session_view.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <ftxui/component/component_base.hpp>
#include <ftxui/component/event.hpp>

#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "minimal/client/sdk/rebuilding.hpp"
#include "policy.hpp"
#include "session_rows.hpp"

namespace minimal::session_view {

namespace {

// The delete confirmation: the kit's modal chrome over a yes/no answered by
// key. Not a filterable menu -- a "type to filter" line over two fixed rows
// read as a picker, and Enter on whichever row the cursor rested on was one
// keystroke from a permanent delete. Here only 'y' deletes; 'n' or Escape
// cancels, and Enter does nothing.
class DeleteConfirm final : public ftxui::ComponentBase {
public:
    DeleteConfirm(const plugins::WidgetKit* widgets, const client::Theme* theme,
                  std::string session_label, std::function<void(bool)> on_answer,
                  std::string title = "delete session?",
                  std::string detail =
                      "its transcript, its subagents and the runs it launched go, permanently")
        : widgets_(widgets),
          theme_(theme),
          label_(std::move(session_label)),
          on_answer_(std::move(on_answer)),
          title_(std::move(title)),
          detail_(std::move(detail)) {}

private:
    ftxui::Element OnRender() override {
        using namespace ftxui;
        return widgets_->ModalFrame(
            *theme_, title_, {text(" " + label_) | bold, text(" " + detail_)},
            {}, "y: delete  ·  n / esc: cancel", client::ModalAccent::Attention);
    }
    bool OnEvent(ftxui::Event event) override {
        using ftxui::Event;
        if (event == Event::Character('y') || event == Event::Character('Y')) {
            on_answer_(true);
            return true;
        }
        if (event == Event::Character('n') || event == Event::Character('N') ||
            event == Event::Escape) {
            on_answer_(false);
            return true;
        }
        return !event.is_mouse();  // a modal: keys go nowhere else
    }
    bool Focusable() const override { return true; }

    const plugins::WidgetKit* widgets_;
    const client::Theme* theme_;
    std::string label_;
    std::function<void(bool)> on_answer_;
    std::string title_;
    std::string detail_;
};

bool IsGroupRow(const std::string& id) { return id.rfind(kGroupRowPrefix, 0) == 0; }

// Whether a page's next_cursor moves the listing on: past the cursor the page
// was asked with, in the (updated_at DESC, id ASC) order, after a non-empty
// page. A server answering anything else -- the same cursor again, one
// behind it, a cursor after an empty page -- would have "load more" fetch the
// same rows forever: the listing ends there instead.
bool CursorAdvances(const std::optional<v1::SessionCursor>& asked, const v1::SessionCursor& next,
                    bool page_empty) {
    if (page_empty) return false;
    if (!asked) return true;
    if (next.updated_at_unix_ms() != asked->updated_at_unix_ms()) {
        return next.updated_at_unix_ms() < asked->updated_at_unix_ms();
    }
    return next.session_id() > asked->session_id();
}
std::string GroupIdOf(const std::string& id) { return id.substr(std::string(kGroupRowPrefix).size()); }

}  // namespace

// --- sessions ------------------------------------------------------------------

struct SessionsState {
    std::mutex mtx;
    // In server delivery order (updated_at DESC): "load more"'s cursor is the
    // last row the SERVER sent, never whatever the current sort shows last.
    std::vector<v1::SessionSummary> sessions;
    bool include_all_dirs = false;
    // The server's next_cursor for this listing: where the next page starts;
    // unset = everything is loaded.
    std::optional<v1::SessionCursor> next;
    bool loading = false;
    std::string error;
    // One load-more in flight per cursor: key repeat on arrow-down-at-end
    // would otherwise append the same page twice.
    bool fetch_in_flight = false;
    // Bumped by every fetch sent; an answer for an older one (a reset fired
    // while it was out) is dropped rather than appended to the new list.
    std::uint64_t generation = 0;
    // Bumped by a reset only: what a group's member fetch answers for. A
    // load-more leaves the groups as they are, so it must not drop one.
    std::uint64_t listing = 0;
    PickerSort sort = PickerSort::kRecent;  // display only: no refetch
    std::string confirm_delete;             // the row asked about; "" = the list
    // Run groups of this project (fetched with the first page), which are
    // unfolded, and their members (fetched on unfold).
    std::vector<v1::GroupSummary> groups;
    // Whether the host has answered a group listing at all: one that never
    // has offers no groups (the plain list, said nothing about); one that
    // has and now fails leaves members missing, which is said.
    bool groups_offered = false;
    std::set<std::string> expanded;
    std::map<std::string, std::vector<v1::SessionSummary>> members;
    // Member fetches out: one per group (an unfold pressed twice asks once).
    std::set<std::string> members_loading;
    // ctrl+k: the row whose retention class is being chosen ("" = none), its
    // label for the chooser's title, the classes the server defines, whether
    // they are still coming, and which ctrl+k asked (an older answer is
    // dropped).
    std::string retention_for;
    std::string retention_label;
    std::vector<v1::RetentionClass> classes;
    bool classes_loading = false;
    std::uint64_t retention_generation = 0;
    std::shared_ptr<client::MenuMemory> memory = std::make_shared<client::MenuMemory>();
    // The chooser's filter and cursor, through the rebuild its classes
    // landing causes; fresh for each ctrl+k.
    std::shared_ptr<client::MenuMemory> retention_memory = std::make_shared<client::MenuMemory>();
    std::shared_ptr<std::atomic<bool>> stale = std::make_shared<std::atomic<bool>>(true);
};

namespace {

// Asks for the first page (`reset`) or the next one. Any thread.
void FetchPage(const std::shared_ptr<SessionsState>& state, plugins::TaskWorker& worker,
               plugins::ClientApi* api, bool reset) {
    plugins::ClientApi::SessionQuery query;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        if (reset) {
            state->sessions.clear();
            state->next.reset();
            // The groups go with the listing now, not when its answer lands:
            // an unfold pressed in between is the new listing's, and kept.
            ++state->listing;
            state->groups.clear();
            state->members.clear();
            state->expanded.clear();
            state->members_loading.clear();
        } else if (state->fetch_in_flight || !state->next) {
            return;
        }
        state->fetch_in_flight = true;
        state->loading = true;
        state->error.clear();
        generation = ++state->generation;
        query.include_all_dirs = state->include_all_dirs;
        // Top level only: a launched run or a group member folds under its
        // launcher (→ opens the children) or its group.
        query.roots_only = true;
        query.limit = client::kSessionListPageSize;
        if (!reset) {
            query.before_updated_at = state->next->updated_at_unix_ms();
            query.before_id = state->next->session_id();
        }
    }
    state->stale->store(true);
    std::optional<v1::SessionCursor> asked;
    if (!reset) {
        std::lock_guard<std::mutex> lock(state->mtx);
        asked = state->next;
    }
    worker.Post([state, api, query, generation, reset, asked] {
        std::string error;
        auto answer = api->ListSessions(query, &error);
        // The groups ride the first page; a host without them lists none.
        std::optional<v1::ListGroupsResponse> groups;
        std::string groups_error;
        if (reset) groups = api->ListGroups(query.include_all_dirs, &groups_error);
        std::lock_guard<std::mutex> lock(state->mtx);
        if (generation != state->generation) return;  // superseded
        state->fetch_in_flight = false;
        state->loading = false;
        if (!answer) {
            if (error.empty()) error = "the session list is unavailable";
            // Shown above the rows already loaded: it says what stopped.
            state->error = reset ? error : "could not load more: " + error;
        } else {
            const auto& page = answer->sessions();
            state->sessions.insert(state->sessions.end(), page.begin(), page.end());
            if (answer->has_next_cursor() &&
                CursorAdvances(asked, answer->next_cursor(), page.empty())) {
                state->next = answer->next_cursor();
            } else {
                state->next.reset();
            }
        }
        if (reset) {
            if (groups) {
                state->groups.assign(groups->groups().begin(), groups->groups().end());
                state->groups_offered = true;
            } else if (answer && state->groups_offered) {
                // The rows are top-level only: a group's members are listed
                // under it, so without the groups they are missing -- said.
                if (groups_error.empty()) groups_error = "the groups are unavailable";
                state->error = "could not list the run groups: " + groups_error;
            }
        }
        state->stale->store(true);
    });
}

// Unfolds a group, fetching its members (from any project) when not yet
// held. Any thread.
void ToggleGroup(const std::shared_ptr<SessionsState>& state, plugins::TaskWorker& worker,
                 plugins::ClientApi* api, const std::string& group_id, bool open) {
    std::uint64_t listing = 0;
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        if (!open) {
            state->expanded.erase(group_id);
            state->stale->store(true);
            return;
        }
        state->expanded.insert(group_id);
        state->stale->store(true);
        if (state->members.count(group_id) != 0) return;
        if (!state->members_loading.insert(group_id).second) return;  // already asked
        listing = state->listing;
    }
    worker.Post([state, api, group_id, listing] {
        // Every member, page by page: the group row counts them all.
        plugins::ClientApi::SessionQuery query;
        query.group_id = group_id;
        query.include_all_dirs = true;
        query.limit = client::kSessionListPageSize;
        std::vector<v1::SessionSummary> members;
        std::string error;
        bool failed = false;
        bool cut = false;
        for (int pages = 0;; ++pages) {
            if (pages == kGroupMemberPages) {
                cut = true;
                break;
            }
            auto answer = api->ListSessions(query, &error);
            if (!answer) {
                failed = true;
                break;
            }
            members.insert(members.end(), answer->sessions().begin(), answer->sessions().end());
            std::optional<v1::SessionCursor> asked;
            if (query.before_updated_at && query.before_id) {
                asked.emplace();
                asked->set_updated_at_unix_ms(*query.before_updated_at);
                asked->set_session_id(*query.before_id);
            }
            if (!answer->has_next_cursor() ||
                !CursorAdvances(asked, answer->next_cursor(), answer->sessions().empty())) {
                break;
            }
            query.before_updated_at = answer->next_cursor().updated_at_unix_ms();
            query.before_id = answer->next_cursor().session_id();
        }
        std::lock_guard<std::mutex> lock(state->mtx);
        // A reset (all dirs, a reopen) since: the group list it answers for
        // is gone, so is the answer -- and the reset cleared what it asked.
        if (listing != state->listing) return;
        state->members_loading.erase(group_id);
        if (failed) {
            if (error.empty()) error = "its members are unavailable";
            state->error = "could not list the group: " + error;
        } else {
            if (cut) {
                state->error = "the group lists its first " + std::to_string(members.size()) +
                               " sessions";
            }
            state->members[group_id] = std::move(members);
        }
        state->stale->store(true);
    });
}

}  // namespace

SessionsView::SessionsView(Seams seams)
    : seams_(seams),
      state_(std::make_shared<SessionsState>()),
      worker_(std::make_unique<plugins::TaskWorker>("session-view", [ui = seams.ui] {
          ui->RequestRedraw();
      })) {}

SessionsView::~SessionsView() = default;

const plugins::ViewSpec& SessionsView::spec() const {
    static const plugins::ViewSpec kSpec{kSessionsViewId, "resume a session",
                                         plugins::ViewPlacement::Modal, {}, kSessionsViewId};
    return kSpec;
}

void SessionsView::OnShow() const {
    {
        // Always this project's first page: a picker that sometimes opened
        // on every project's sessions surprised more than it helped.
        std::lock_guard<std::mutex> lock(state_->mtx);
        state_->include_all_dirs = false;
        state_->confirm_delete.clear();
        state_->retention_for.clear();
        state_->memory = std::make_shared<client::MenuMemory>();
    }
    FetchPage(state_, *worker_, seams_.api, /*reset=*/true);
}

ftxui::Component SessionsView::component() {
    plugins::TaskWorker* worker = worker_.get();
    auto build = [seams = seams_, state = state_, worker, theme = &theme_]() -> ftxui::Component {
        // A snapshot, and the lock released before the kit is called: the
        // menu may run its row builder (which locks) while it is built.
        std::string id;
        std::vector<v1::SessionSummary> sessions;
        bool has_more = false;
        client::MenuStatus status;
        PickerGroups groups;
        std::string retention_for;
        std::string retention_label;
        std::vector<v1::RetentionClass> classes;
        bool classes_loading = false;
        std::shared_ptr<client::MenuMemory> retention_memory;
        {
            std::lock_guard<std::mutex> lock(state->mtx);
            id = state->confirm_delete;
            sessions = state->sessions;
            has_more = state->next.has_value();
            status = {state->loading, state->error, state->memory};
            groups.groups = state->groups;
            groups.expanded = state->expanded;
            groups.members = state->members;
            retention_for = state->retention_for;
            retention_label = state->retention_label;
            classes = state->classes;
            classes_loading = state->classes_loading;
            retention_memory = state->retention_memory;
        }
        groups.project_root = seams.api->ProjectRoot();
        const auto close = [ui = seams.ui] { ui->CloseView(kSessionsViewId); };
        // Every session the rows can name: the page and the unfolded members.
        std::vector<v1::SessionSummary> known = sessions;
        for (const auto& [group_id, members] : groups.members) {
            known.insert(known.end(), members.begin(), members.end());
        }

        if (!retention_for.empty()) {
            // ctrl+k: the classes, by name (durations live in the server's
            // settings; shown here for orientation). The list it was opened
            // from is hidden behind it: the title says which row this is.
            client::FilterableMenuSpec chooser{
                .window_title = (IsGroupRow(retention_for) ? "keep group: " : "keep session: ") +
                                retention_label,
                .hint_line = " enter: set  ·  esc: back",
                .empty_message = " (no retention classes)",
            };
            chooser.status = {classes_loading, "", retention_memory};
            const auto back = [state] {
                std::lock_guard<std::mutex> back_lock(state->mtx);
                state->retention_for.clear();
                state->stale->store(true);
            };
            return seams.widgets->FilterableMenuModal(
                [classes](const std::string& filter) {
                    std::vector<client::MenuRow> rows;
                    const std::string lowered = client::ToLower(filter);
                    for (const auto& entry : classes) {
                        if (!client::MatchesFilter(lowered, {entry.name()})) continue;
                        rows.push_back({entry.name(), entry.name(), false, {},
                                        RetentionClassDetail(entry.seconds())});
                    }
                    return rows;
                },
                chooser,
                {.on_select =
                     [state, worker, api = seams.api, retention_for, back](const client::MenuRow& row) {
                         const std::string cls = row.id;
                         back();
                         worker->Post([state, worker, api, retention_for, cls] {
                             std::string error;
                             const bool ok =
                                 IsGroupRow(retention_for)
                                     ? api->SetGroupRetention(GroupIdOf(retention_for), cls, &error)
                                     : api->SetSessionRetention(retention_for, cls, &error)
                                           .has_value();
                             FetchPage(state, *worker, api, /*reset=*/true);
                             if (!ok) {
                                 std::lock_guard<std::mutex> error_lock(state->mtx);
                                 state->error = "retention not changed: " + error;
                             }
                         });
                     },
                 .on_close = back},
                *theme);
        }

        if (!id.empty() && IsGroupRow(id)) {
            const std::string group_id = GroupIdOf(id);
            std::string label = group_id;
            for (const auto& group : groups.groups) {
                // Tagged: the one asked about, among any of the same label.
                if (group.group_id() == group_id) label = GroupSummaryLine(group, 0, true);
            }
            return ftxui::Make<DeleteConfirm>(
                seams.widgets, theme, std::move(label),
                [state, worker, api = seams.api, group_id](bool confirmed) {
                    {
                        std::lock_guard<std::mutex> back_lock(state->mtx);
                        state->confirm_delete.clear();
                        state->stale->store(true);
                    }
                    if (!confirmed) return;
                    worker->Post([state, worker, api, group_id] {
                        std::string error;
                        const bool deleted = api->DeleteGroup(group_id, &error);
                        FetchPage(state, *worker, api, /*reset=*/true);
                        if (!deleted) {
                            std::lock_guard<std::mutex> error_lock(state->mtx);
                            state->error = "delete failed: " + error;
                        }
                    });
                },
                "delete this group's sessions?",
                "every member, its subagents and launched runs go; the group's record stays");
        }

        if (!id.empty()) {
            // Destructive and permanent: it asks.
            std::string label = id;
            int launched = 0;
            for (const auto& session : known) {
                if (session.session_id() != id) continue;
                if (!session.name().empty()) label = client::StripControlChars(session.name());
                launched = session.launched_count();
            }
            // The cascade's reach, before the y: the runs it launched go too.
            if (launched > 0) {
                label += " and " + std::to_string(launched) +
                         (launched == 1 ? " run it launched" : " runs it launched");
            }
            return ftxui::Make<DeleteConfirm>(
                seams.widgets, theme, std::move(label),
                [state, worker, api = seams.api, id](bool confirmed) {
                         {
                             std::lock_guard<std::mutex> back_lock(state->mtx);
                             state->confirm_delete.clear();
                             state->stale->store(true);
                         }
                         if (!confirmed) return;
                         worker->Post([state, worker, api, id] {
                             std::string error;
                             const bool deleted = api->DeleteSession(id, &error);
                             // The removed row drops out of a fresh list.
                             FetchPage(state, *worker, api, /*reset=*/true);
                             if (!deleted) {
                                 std::lock_guard<std::mutex> error_lock(state->mtx);
                                 state->error = "delete failed: " + error;
                             }
                         });
                });
        }

        client::FilterableMenuSpec spec{
            .window_title = "resume a session",
            .hint_line = " enter: open  ·  →: children / unfold  ·  ctrl+k: keep  ·  "
                         "ctrl+d: delete  ·  tab: sort  ·  ctrl+a: all dirs  ·  esc: close",
            .status_suffix =
                [state](const std::string& filter) {
                    std::lock_guard<std::mutex> suffix_lock(state->mtx);
                    std::string suffix =
                        state->sort == PickerSort::kRecent ? "  ·  sort: recent" : "  ·  sort: name";
                    suffix += state->include_all_dirs ? "  ·  all dirs" : "  ·  this project";
                    // ↓ loads the next page only unfiltered (on_extra_key):
                    // under a filter the hint sent the user pressing it forever.
                    if (state->next) {
                        suffix += filter.empty() ? "  ·  more below (↓ to load)"
                                                 : "  ·  more stored (clear the filter to load)";
                    }
                    return suffix;
                },
            .empty_message = " (no other stored sessions here)",
            .empty_threshold = 1,  // the "+ new session" row is always there
        };
        spec.status = std::move(status);
        return seams.widgets->FilterableMenuModal(
            [state, sessions, groups](const std::string& filter) {
                PickerSort sort;
                {
                    std::lock_guard<std::mutex> rows_lock(state->mtx);
                    sort = state->sort;
                }
                std::vector<client::MenuRow> rows;
                for (const auto& row : BuildPickerRows(sessions, filter, sort, 0, groups)) {
                    rows.push_back({row.label, row.session_id});
                }
                return rows;
            },
            spec,
            {.on_select =
                 [actions = seams.actions, known, close, state, worker, api = seams.api,
                  groups](const client::MenuRow& row) {
                     if (IsGroupRow(row.id)) {  // enter folds and unfolds, like →/←
                         const std::string group_id = GroupIdOf(row.id);
                         ToggleGroup(state, *worker, api, group_id,
                                     groups.expanded.count(group_id) == 0);
                         return;
                     }
                     if (row.id.empty()) {
                         actions->NewTab();  // the "+ new session" row
                     } else {
                         bool is_live = false;
                         for (const auto& session : known) {
                             if (session.session_id() == row.id) is_live = session.is_live();
                         }
                         actions->OpenSession(row.id, is_live);
                     }
                     close();
                 },
             .on_close = close,
             .on_extra_key =
                 [state, worker, api = seams.api, has_more, known, groups, ui = seams.ui,
                  target = seams.children_target](
                     const ftxui::Event& event, const client::MenuContext& ctx,
                     const std::function<void()>& rebuild) {
                     using ftxui::Event;
                     const std::string selected =
                         ctx.selected < 0 ? std::string() : ctx.rows[ctx.selected].id;
                     if (event == Event::ArrowRight || event == Event::ArrowLeft) {
                         if (IsGroupRow(selected)) {
                             ToggleGroup(state, *worker, api, GroupIdOf(selected),
                                         event == Event::ArrowRight);
                             return true;
                         }
                         if (event == Event::ArrowLeft || selected.empty() || target == nullptr) {
                             return false;
                         }
                         // → on a row with children: its subagents and runs.
                         for (const auto& session : known) {
                             if (session.session_id() != selected || session.child_count() == 0) {
                                 continue;
                             }
                             {
                                 std::lock_guard<std::mutex> target_lock(target->mtx);
                                 target->session_id = selected;
                             }
                             ui->ShowView(kSubagentsViewId);
                             return true;
                         }
                         return false;
                     }
                     if (event == Event::CtrlK) {  // the class this row is kept under
                         if (selected.empty()) return true;
                         std::uint64_t asked = 0;
                         {
                             std::lock_guard<std::mutex> key_lock(state->mtx);
                             state->retention_for = selected;
                             std::string label = selected;
                             if (IsGroupRow(selected)) {
                                 for (const auto& group : groups.groups) {
                                     // As the list row names it.
                                     if (group.group_id() == GroupIdOf(selected)) {
                                         label = GroupDisplayName(group.title(), group.name());
                                     }
                                 }
                             } else {
                                 for (const auto& session : known) {
                                     if (session.session_id() == selected &&
                                         !session.name().empty()) {
                                         label = client::StripControlChars(session.name());
                                     }
                                 }
                             }
                             state->retention_label = std::move(label);
                             state->retention_memory = std::make_shared<client::MenuMemory>();
                             state->classes.clear();
                             state->classes_loading = true;
                             asked = ++state->retention_generation;
                             state->stale->store(true);
                         }
                         worker->Post([state, api, asked] {
                             std::string error;
                             auto classes = api->RetentionClasses(&error);
                             std::lock_guard<std::mutex> lock(state->mtx);
                             if (asked != state->retention_generation) return;  // superseded
                             state->classes_loading = false;
                             if (classes) {
                                 state->classes.assign(classes->classes().begin(),
                                                       classes->classes().end());
                             } else {
                                 state->retention_for.clear();
                                 state->error = "retention classes unavailable: " + error;
                             }
                             state->stale->store(true);
                         });
                         return true;
                     }
                     if (event == Event::CtrlD) {  // the new-session row has nothing to delete
                         if (ctx.selected < 0 || ctx.rows[ctx.selected].id.empty()) return true;
                         const std::string& id = ctx.rows[ctx.selected].id;
                         if (IsGroupRow(id)) {
                             // As for a live session below: refused up front,
                             // not after the confirmation.
                             const bool live = std::any_of(
                                 groups.groups.begin(), groups.groups.end(),
                                 [&id](const v1::GroupSummary& group) {
                                     return group.group_id() == GroupIdOf(id) &&
                                            group.live_count() > 0;
                                 });
                             std::lock_guard<std::mutex> key_lock(state->mtx);
                             if (live) {
                                 state->error = "a group with live (\u25CF) sessions cannot be "
                                                "deleted -- they have to end first";
                             } else {
                                 state->confirm_delete = id;
                             }
                             state->stale->store(true);
                             return true;
                         }
                         // The server refuses to delete a live (●) session --
                         // after the user had gone through the confirmation.
                         // Said up front instead.
                         const bool live = std::any_of(
                             known.begin(), known.end(), [&id](const auto& session) {
                                 return session.session_id() == id && session.is_live();
                             });
                         std::lock_guard<std::mutex> key_lock(state->mtx);
                         if (live) {
                             state->error = "a live (\u25CF) session cannot be deleted -- it "
                                            "has to end first";
                         } else {
                             state->confirm_delete = id;
                         }
                         state->stale->store(true);
                         return true;
                     }
                     if (event == Event::Tab) {  // display only: no refetch
                         {
                             std::lock_guard<std::mutex> key_lock(state->mtx);
                             state->sort = state->sort == PickerSort::kRecent ? PickerSort::kName
                                                                              : PickerSort::kRecent;
                         }
                         rebuild();
                         return true;
                     }
                     if (event == Event::CtrlA) {  // changes what the server is asked for
                         {
                             std::lock_guard<std::mutex> key_lock(state->mtx);
                             state->include_all_dirs = !state->include_all_dirs;
                         }
                         FetchPage(state, *worker, api, /*reset=*/true);
                         return true;
                     }
                     // Past the last loaded row, unfiltered: the next page.
                     if (event == Event::ArrowDown && has_more && ctx.filter.empty() &&
                         !ctx.rows.empty() &&
                         ctx.selected == static_cast<int>(ctx.rows.size()) - 1) {
                         FetchPage(state, *worker, api, /*reset=*/false);
                         return true;
                     }
                     return false;
                 }},
            *theme);
    };
    // Escape is the view's while a step is open or a filter is typed: the
    // menu clears the filter first, as its hint says, instead of the host
    // closing the picker.
    return ftxui::Make<client::RebuildingComponent>(state_->stale, std::move(build), [state = state_] {
        std::lock_guard<std::mutex> lock(state->mtx);
        return !state->confirm_delete.empty() || !state->retention_for.empty() ||
               !state->memory->filter.empty();
    });
}

// --- subagents -----------------------------------------------------------------

struct SubagentsState {
    std::mutex mtx;
    std::string parent;
    // In server delivery order (updated_at DESC), every page loaded so far.
    std::vector<v1::SessionSummary> children;
    // Asked of the server: without it, only the active children (live and
    // not ended) are listed.
    bool include_ended = false;
    // Where the next page starts; unset = everything is loaded.
    std::optional<v1::SessionCursor> next;
    bool loading = false;
    bool fetch_in_flight = false;  // one load-more per cursor (key repeat)
    std::string error;
    std::uint64_t generation = 0;
    std::shared_ptr<client::MenuMemory> memory = std::make_shared<client::MenuMemory>();
    std::shared_ptr<std::atomic<bool>> stale = std::make_shared<std::atomic<bool>>(true);
};

namespace {

// The children of state->parent, server-filtered and paged: the first page
// (`reset`) or the next one. Any thread.
void FetchChildren(const std::shared_ptr<SubagentsState>& state, plugins::TaskWorker& worker,
                   plugins::ClientApi* api, bool reset) {
    plugins::ClientApi::SessionQuery query;
    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        if (state->parent.empty()) return;
        if (reset) {
            state->children.clear();
            state->next.reset();
        } else if (state->fetch_in_flight || !state->next) {
            return;
        }
        state->fetch_in_flight = true;
        state->loading = true;
        state->error.clear();
        generation = ++state->generation;
        query.children_of = state->parent;
        query.limit = client::kSessionListPageSize;
        if (!state->include_ended) {
            query.live_states = {v1::SESSION_LIVE_STATE_IDLE, v1::SESSION_LIVE_STATE_RUNNING,
                                 v1::SESSION_LIVE_STATE_WAITING};
        }
        if (!reset) {
            query.before_updated_at = state->next->updated_at_unix_ms();
            query.before_id = state->next->session_id();
        }
    }
    state->stale->store(true);
    std::optional<v1::SessionCursor> asked;
    if (!reset) {
        std::lock_guard<std::mutex> lock(state->mtx);
        asked = state->next;
    }
    worker.Post([state, api, query, generation, reset, asked] {
        std::string error;
        auto answer = api->ListSessions(query, &error);
        std::lock_guard<std::mutex> lock(state->mtx);
        if (generation != state->generation) return;  // reopened or re-asked meanwhile
        state->fetch_in_flight = false;
        state->loading = false;
        if (answer) {
            state->children.insert(state->children.end(), answer->sessions().begin(),
                                   answer->sessions().end());
            if (answer->has_next_cursor() &&
                CursorAdvances(asked, answer->next_cursor(), answer->sessions().empty())) {
                state->next = answer->next_cursor();
            } else {
                state->next.reset();
            }
        } else {
            if (error.empty()) error = "the children list is unavailable";
            state->error = reset ? error : "could not load more: " + error;
        }
        state->stale->store(true);
    });
}

}  // namespace

SubagentsView::SubagentsView(Seams seams)
    : seams_(seams),
      state_(std::make_shared<SubagentsState>()),
      worker_(std::make_unique<plugins::TaskWorker>("session-view", [ui = seams.ui] {
          ui->RequestRedraw();
      })) {}

SubagentsView::~SubagentsView() = default;

const plugins::ViewSpec& SubagentsView::spec() const {
    static const plugins::ViewSpec kSpec{kSubagentsViewId, "subagents and runs",
                                         plugins::ViewPlacement::Modal, {}, kSubagentsViewId};
    return kSpec;
}

void SubagentsView::OnShow() const {
    // The session the picker's → named, else the focused session's children
    // -- a nested subagent's tab lists its own.
    std::string parent;
    if (seams_.children_target != nullptr) {
        std::lock_guard<std::mutex> lock(seams_.children_target->mtx);
        parent = std::exchange(seams_.children_target->session_id, std::string());
    }
    if (parent.empty()) parent = seams_.focus->FocusedSessionId();
    {
        std::lock_guard<std::mutex> lock(state_->mtx);
        state_->parent = parent;
        state_->children.clear();
        state_->next.reset();
        state_->include_ended = false;
        state_->memory = std::make_shared<client::MenuMemory>();
        state_->error = parent.empty() ? "no session is focused" : "";
        state_->loading = false;
        state_->fetch_in_flight = false;
        ++state_->generation;  // an answer for the previous opening is dropped
    }
    state_->stale->store(true);
    FetchChildren(state_, *worker_, seams_.api, /*reset=*/true);
}

ftxui::Component SubagentsView::component() {
    plugins::TaskWorker* worker = worker_.get();
    auto build = [seams = seams_, state = state_, worker, theme = &theme_]() -> ftxui::Component {
        bool include_ended = false;
        bool has_more = false;
        std::vector<v1::SessionSummary> children;
        client::MenuStatus status;
        {
            std::lock_guard<std::mutex> lock(state->mtx);  // a snapshot; released before the kit
            include_ended = state->include_ended;
            has_more = state->next.has_value();
            children = state->children;
            status = {state->loading, state->error, state->memory};
        }
        const auto close = [ui = seams.ui] { ui->CloseView(kSubagentsViewId); };
        client::FilterableMenuSpec spec{
            .window_title = "subagents and runs",
            .hint_line = " enter: open  ·  ctrl+a: " +
                         std::string(include_ended ? "hide ended" : "show ended") +
                         "  ·  esc: close",
            .status_suffix =
                [has_more](const std::string& filter) {
                    // ↓ loads the next page only unfiltered (on_extra_key).
                    if (!has_more) return std::string();
                    return std::string(filter.empty() ? "  ·  more below (↓ to load)"
                                                      : "  ·  more stored (clear the filter to load)");
                },
            .empty_message = include_ended
                                 ? " (no subagents or runs)"
                                 : " (none active -- ctrl+a shows ended ones)",
        };
        spec.status = std::move(status);
        return seams.widgets->FilterableMenuModal(
            [children](const std::string& filter) {
                std::vector<client::MenuRow> rows;
                for (const auto& row : BuildSubagentPickerRows(children, filter)) {
                    rows.push_back({row.label, row.session_id});
                }
                return rows;
            },
            spec,
            {.on_select =
                 [actions = seams.actions, children, close](const client::MenuRow& row) {
                     for (const auto& child : children) {
                         if (child.session_id() != row.id) continue;
                         // Shown in the focused tab: a run is a member of its
                         // launcher's unit.
                         actions->SelectMember(row.id);
                         close();
                         return;
                     }
                 },
             .on_close = close,
             .on_extra_key =
                 [state, worker, api = seams.api, has_more](
                     const ftxui::Event& event, const client::MenuContext& ctx,
                     const std::function<void()>&) {
                     if (event == ftxui::Event::CtrlA) {  // changes what the server is asked for
                         {
                             std::lock_guard<std::mutex> key_lock(state->mtx);
                             state->include_ended = !state->include_ended;
                         }
                         state->stale->store(true);  // the hint line, with or without a fetch
                         FetchChildren(state, *worker, api, /*reset=*/true);
                         return true;
                     }
                     // Past the last loaded row, unfiltered: the next page.
                     if (event == ftxui::Event::ArrowDown && has_more && ctx.filter.empty() &&
                         !ctx.rows.empty() &&
                         ctx.selected == static_cast<int>(ctx.rows.size()) - 1) {
                         FetchChildren(state, *worker, api, /*reset=*/false);
                         return true;
                     }
                     return false;
                 }},
            *theme);
    };
    // A typed filter: Escape clears it first (the menu's hint), not the host.
    return ftxui::Make<client::RebuildingComponent>(state_->stale, std::move(build), [state = state_] {
        std::lock_guard<std::mutex> lock(state->mtx);
        return !state->memory->filter.empty();
    });
}

}  // namespace minimal::session_view
