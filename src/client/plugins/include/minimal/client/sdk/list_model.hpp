#pragma once

// The filterable, paged list/tree widget's contract and model: what a view
// hands the widget kit (WidgetKit::ListView / ListFinder, widgets.hpp) and
// the state machine both draw from. No FTXUI here -- the kit owns the look;
// this owns what is loaded, what is shown and where the cursor is, so every
// kit renders the same rows for the same source.
//
// THE SHAPE. A view declares its filters (free text, toggle chips, drop-down
// choices) and implements a ListDataSource: one page of rows for a filter
// state, a parent (a tree's lazy children) and a cursor. The ListModel pages
// through it on the view's worker, flattens the unfolded tree, keeps the
// cursor on a row by id across refetches, and remembers the filter state,
// the unfolded rows and the cursor per scope (a session id), so switching
// back to a session finds its list as it was left.
//
// THREADING. Every ListModel call is the UI thread's (render, an event). A
// fetch runs through Options::post -- the view's TaskWorker for a server
// query, inline for a list held in memory -- and lands in an inbox the next
// Pump() applies, so the model's own state is never touched off the UI
// thread. A page answered for a filter state that has since changed is
// dropped, never shown.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "minimal/client/sdk/declared_action.hpp"

namespace minimal::client {

// --- Filters ----------------------------------------------------------------

// One chip of a toggles filter ("running", "failed"): on or off, flipped by
// its own key (`action`, one of the view's ViewSpec::actions), a click, or
// Tab to it plus Space.
struct ListToggle {
    std::string id;
    std::string label;
    std::string action = {};   // "" = no key of its own
    bool on_by_default = true;
    // What a compact header (ListViewSpec::compact_header, a side column)
    // shows instead of `label`: "" = the label.
    std::string short_label = {};
};

// One entry of a drop-down.
struct ListChoice {
    std::string id;
    std::string label;
};

enum class ListFilterKind {
    // Free text, typed in the list's finder (never in the embedded list,
    // which takes no text). At most one per list.
    Text,
    // Checkboxes: a row passes when its toggle is on (the source decides
    // what that means).
    Toggles,
    // A drop-down: exactly one choice holds; the first is the default.
    Choice,
};

struct ListFilter {
    ListFilterKind kind = ListFilterKind::Toggles;
    std::string id;      // its key in ListFilterState
    std::string label;   // "status", "scope" -- the header names it
    std::vector<ListToggle> toggles;   // Toggles
    std::vector<ListChoice> choices;   // Choice
    // Choice: the key that steps to the next choice ("" = none; the
    // drop-down still opens with Tab + Space or a click). Declared with at
    // least its first choice (ListModel::SetChoices adds the rest later).
    std::string action = {};
};

// What the filters are set to: what a page is fetched for, and what is
// remembered per scope.
struct ListFilterState {
    std::string text;
    std::map<std::string, bool> toggles;          // toggle id -> on
    std::map<std::string, std::string> choices;   // Choice filter id -> choice id

    // A toggle the state does not name is on (a source's default reading).
    bool IsOn(std::string_view toggle_id) const;
    // "" when the filter names no choice.
    std::string ChoiceOf(std::string_view filter_id) const;
    bool operator==(const ListFilterState&) const = default;
};

// Every toggle at its default, every drop-down at its first choice.
ListFilterState DefaultFilterState(const std::vector<ListFilter>& filters);

// --- Rows, pages, the source ------------------------------------------------

// One row. `id` is unique across the whole list (a tree's too): the cursor,
// the unfolded set and the remembered state are keyed by it.
struct ListRow {
    std::string id;
    // Unfolding it fetches its children (ListPageRequest::parent_id = id),
    // once, lazily.
    bool has_children = false;
    // A group label or a note: shown, never the cursor's.
    bool selectable = true;
    // Shown open until the user folds it (a tree's live branch), where a
    // row is otherwise shown closed until unfolded. Read on every refetch:
    // a row the source stops answering open folds again -- unless the user
    // unfolded it, and one it starts answering open opens, unless the user
    // folded it (ListMemory).
    bool open_by_default = false;
    // The view's own data, for its row renderer (ListItem<T>, below). Shared
    // and immutable: a row is copied freely.
    std::shared_ptr<const void> item;
};

// The view's own data of a row its source built with `T` (nullptr for a row
// without data). The view made the row, so it knows `T`.
template <typename T>
const T* ListItem(const ListRow& row) {
    return static_cast<const T*>(row.item.get());
}

struct ListPageRequest {
    ListFilterState filter;
    std::string parent_id;   // "" = the top level; else that row's children
    std::string cursor;      // "" = the first page; else the last page's next_cursor
    int limit = 0;           // rows wanted (the model's page size, or more on a refresh)
};

struct ListPage {
    std::vector<ListRow> rows;
    // Where the next page starts, opaque to the model: "" = this was the
    // last. Never inferred from a short page.
    std::string next_cursor;
};

// Where a list's rows come from: the server (a paged query) or memory (a
// cache the view keeps, paged by PageLocally).
class ListDataSource {
public:
    virtual ~ListDataSource() = default;
    // One page. Runs where Options::post puts it -- off the UI thread for a
    // blocking query -- so it reads only what is safe from there. nullopt:
    // it failed, and `error` says why (shown where the page's rows would
    // have been: after the rows already loaded).
    virtual std::optional<ListPage> Fetch(const ListPageRequest& request,
                                          std::string& error) = 0;
    // Moves whenever what Fetch would answer changed with no filter change
    // (a push landed): the model refetches what it shows, keeping the
    // cursor's row. Any thread may move it; read on the UI thread. A source
    // that never changes leaves it at 0.
    virtual std::uint64_t Generation() const { return 0; }
};

// A page of `rows` (already filtered, in order) for a source held in
// memory: the cursor is the index the page starts at.
ListPage PageLocally(std::vector<ListRow> rows, const std::string& cursor, int limit);

// --- Actions ----------------------------------------------------------------

// The list widget's keys: shared ids, so one rebinding in keybindings.json
// moves them in every list. A list view declares them in its
// ViewSpec::actions (ListActions()), with its filters' own keys beside.
inline constexpr std::string_view kListUp = "list.up";
inline constexpr std::string_view kListDown = "list.down";
inline constexpr std::string_view kListPageUp = "list.page_up";
inline constexpr std::string_view kListPageDown = "list.page_down";
inline constexpr std::string_view kListFirst = "list.first";
inline constexpr std::string_view kListLast = "list.last";
inline constexpr std::string_view kListFold = "list.fold";
inline constexpr std::string_view kListUnfold = "list.unfold";
inline constexpr std::string_view kListSelect = "list.select";
inline constexpr std::string_view kListFind = "list.find";
inline constexpr std::string_view kListNextControl = "list.next_control";
inline constexpr std::string_view kListToggleControl = "list.toggle_control";

// The list.* actions with their defaults: arrows, page keys, home/end,
// ←/→ to fold, enter, `/` for the finder, tab to the filter controls and
// space to flip one. None is a word-motion key (alt+←/→, alt+b/f).
std::vector<plugins::DeclaredAction> ListActions();

// --- Remembered state --------------------------------------------------------

// What a list remembers per scope.
struct ListMemory {
    ListFilterState filter;
    // The user's folds, which win over ListRow::open_by_default: the rows
    // they opened, and the rows they closed.
    std::set<std::string> unfolded;
    std::set<std::string> folded;
    std::string selected_id;          // the cursor's row ("" = the first)
    int scroll = 0;                   // the first row in view
    // The top level's rows when the scope was left: a return asks for as
    // many at once, so a cursor and scroll past the first page come back.
    int top_rows = 0;
};

// --- The model --------------------------------------------------------------

class ListModel {
public:
    struct Options {
        std::vector<ListFilter> filters;
        int page_size = 0;   // 0: kListPageSize
        // Runs a fetch: the view's worker (TaskWorker::Post) for a blocking
        // source. Unset: inline, on the calling thread (a source in memory).
        std::function<void(std::function<void()>)> post;
        // Asked after a fetch lands off the UI thread (HostUi::RequestRedraw):
        // the frame that applies it.
        std::function<void()> redraw;
    };

    // One line of the flattened tree, as the kit draws it.
    struct Line {
        enum class Kind {
            Row,       // `row`
            More,      // the node has a next page (fetched once in view)
            Loading,   // the node's page is being fetched
            Error,     // the node's last fetch failed: `error`
        };
        Kind kind = Kind::Row;
        ListRow row;               // Row only
        std::string parent_id;     // the node it belongs to ("" = top level)
        int depth = 0;
        bool unfolded = false;     // Row with children: shown open
        std::string error;         // Error only
    };

    // The rows in view: `first` is an index into Lines(), `count` how many.
    struct Window {
        int first = 0;
        int count = 0;
    };

    ListModel(std::shared_ptr<ListDataSource> source, Options options);
    ~ListModel();
    ListModel(const ListModel&) = delete;
    ListModel& operator=(const ListModel&) = delete;

    // Applies what landed (pages, a source generation change) and fetches
    // what the shown tree still lacks. The kit calls it before every render
    // and event; true when anything changed.
    bool Pump();

    // --- scope: the remembered state ---
    // The state is kept per scope key -- the session a list is about; ""
    // is a scope too. Switching saves the current one and restores the
    // key's (or the defaults, the first time), and refetches. The most
    // recent kListMemoryScopes scopes are kept.
    void SetScope(const std::string& key);
    const std::string& Scope() const { return scope_; }
    // The current scope's state as it stands.
    ListMemory Memory() const;

    // --- filters ---
    const std::vector<ListFilter>& Filters() const { return options_.filters; }
    const ListFilterState& Filter() const { return memory_.filter; }
    // Each refetches from the first page when it changed something.
    void SetText(const std::string& text);
    void SetToggle(const std::string& toggle_id, bool on);
    void FlipToggle(const std::string& toggle_id);
    void SetChoice(const std::string& filter_id, const std::string& choice_id);
    // To the next (+1) or previous (-1) choice, wrapping.
    void StepChoice(const std::string& filter_id, int direction);
    // Replaces a drop-down's choices -- ones the view learns after it was
    // built (a server's list). Declare the drop-down with its first choice
    // (the default) already: a kit lays out the controls the filters have
    // when it is built, and a drop-down with none has no control. Every
    // scope whose choice is gone falls back to the first, and the current
    // one refetches if its did.
    void SetChoices(const std::string& filter_id, std::vector<ListChoice> choices);
    // Fetches again what is shown (a manual refresh).
    void Reload();

    // --- what is shown ---
    const std::vector<Line>& Lines() const { return lines_; }
    // Index into Lines() of the cursor's row, -1 when no row is selectable.
    int Selected() const { return selected_; }
    // The cursor's row, nullptr when none.
    const ListRow* SelectedRow() const;
    // The first page of the top level has landed (an empty list is known).
    bool Loaded() const;
    // A fetch of the top level is in flight (the first page or a refetch).
    bool Loading() const;
    // The top level's last failure ("" when none).
    const std::string& Error() const;

    // --- navigation (the cursor skips what is not a selectable row) ---
    // Down past the last loaded row fetches the next page and moves into it
    // (at once for a source in memory; on a later key for one on a worker).
    void Move(int delta);
    void MoveToFirst();
    void MoveToLast();
    // By the last window's height, less one row of overlap.
    void Page(int direction);
    // A click: the line at `index`, when it is a selectable row.
    bool SelectLine(int index);
    // The row `id`: true when it is loaded and now selected. False otherwise:
    // the id is remembered and takes the cursor when its row lands.
    bool SelectId(const std::string& id);
    // ←: an open row folds; a closed one (or a leaf) moves to its parent.
    void Fold();
    // →: a closed row with children opens (fetching them the first time);
    // an open one moves to its first child.
    void Unfold();
    // A click on the fold glyph.
    void FlipFold(const std::string& id);

    // --- virtualization ---
    // The lines to draw in `height` rows: the scroll moves only as far as
    // keeps the cursor in view, and a More line in view fetches its node's
    // next page (unless that node's last fetch failed: then the cursor
    // stepping onto it, or a click, retries). Only Window().count lines are
    // ever rendered; the window always fits Lines() as it stands.
    Window Viewport(int height);

private:
    struct Node {
        std::vector<ListRow> rows;
        std::string cursor;        // the next page's ("" = complete)
        bool requested = false;    // a first page was asked for
        bool landed = false;       // an answer (rows or a failure) arrived
        bool loading = false;
        bool appending = false;    // the fetch in flight is a next page
        std::uint64_t seq = 0;     // the latest request's number: older answers drop
        std::string error;
    };
    struct Landed;
    struct Inbox;

    void Restart();    // the filter (or scope) changed: drop everything, refetch
    void Refresh();    // the source changed: refetch what is shown, in place
    void Request(const std::string& parent_id, bool append, int limit);
    void Apply(Landed landed);
    void Rebuild();    // lines_ from nodes_, the cursor re-anchored by id
    void AppendNode(const std::string& parent_id, int depth, std::set<std::string>& path);
    int FirstSelectable(int from, int step) const;
    // The fold state of a row: the user's choice, else the row's default.
    bool IsOpen(const ListRow& row) const;
    void Open(const std::string& id);
    void Close(const ListRow& row);
    bool FetchAfter(int index);   // a "more" right below `index`: asked for
    void Anchor();     // memory_.selected_id <- the cursor's row

    std::shared_ptr<ListDataSource> source_;
    Options options_;
    std::shared_ptr<Inbox> inbox_;
    std::map<std::string, Node> nodes_;   // "" = the top level
    std::vector<Line> lines_;
    int selected_ = -1;
    int last_height_ = 1;
    bool started_ = false;                // the first Pump fetched
    std::uint64_t epoch_ = 0;             // bumped by every Restart: older pages drop
    std::uint64_t next_seq_ = 0;          // every request's own number
    std::uint64_t seen_generation_ = 0;
    int restore_rows_ = 0;                // the next top-level first page's size (SetScope)
    std::string scope_;
    ListMemory memory_;
    std::map<std::string, ListMemory> remembered_;
    std::vector<std::string> recency_;    // scopes, least recent first
};

}  // namespace minimal::client
