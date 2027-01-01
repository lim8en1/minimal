#include "minimal/client/sdk/list_model.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>

#include "minimal/client/sdk/policy.hpp"

namespace minimal::client {

// --- Filters ----------------------------------------------------------------

bool ListFilterState::IsOn(std::string_view toggle_id) const {
    const auto it = toggles.find(std::string(toggle_id));
    return it == toggles.end() || it->second;
}

std::string ListFilterState::ChoiceOf(std::string_view filter_id) const {
    const auto it = choices.find(std::string(filter_id));
    return it == choices.end() ? std::string() : it->second;
}

ListFilterState DefaultFilterState(const std::vector<ListFilter>& filters) {
    ListFilterState state;
    for (const auto& filter : filters) {
        if (filter.kind == ListFilterKind::Toggles) {
            for (const auto& toggle : filter.toggles) {
                state.toggles[toggle.id] = toggle.on_by_default;
            }
        } else if (filter.kind == ListFilterKind::Choice && !filter.choices.empty()) {
            state.choices[filter.id] = filter.choices.front().id;
        }
    }
    return state;
}

ListPage PageLocally(std::vector<ListRow> rows, const std::string& cursor, int limit) {
    std::size_t start = 0;
    if (!cursor.empty()) {
        // A cursor this function did not write (or one past a list that
        // shrank since) starts nowhere rather than throwing.
        const auto [end, error] = std::from_chars(cursor.data(), cursor.data() + cursor.size(), start);
        if (error != std::errc() || end != cursor.data() + cursor.size()) start = rows.size();
    }
    start = std::min(start, rows.size());
    const std::size_t stop =
        limit <= 0 ? rows.size() : std::min(rows.size(), start + static_cast<std::size_t>(limit));
    ListPage page;
    page.rows.assign(std::make_move_iterator(rows.begin() + static_cast<std::ptrdiff_t>(start)),
                     std::make_move_iterator(rows.begin() + static_cast<std::ptrdiff_t>(stop)));
    if (stop < rows.size()) page.next_cursor = std::to_string(stop);
    return page;
}

std::vector<plugins::DeclaredAction> ListActions() {
    return {
        {std::string(kListUp), "up", "list: cursor up"},
        {std::string(kListDown), "down", "list: cursor down"},
        {std::string(kListPageUp), "pageup", "list: a page up"},
        {std::string(kListPageDown), "pagedown", "list: a page down"},
        {std::string(kListFirst), "home", "list: the first row"},
        {std::string(kListLast), "end", "list: the last row"},
        {std::string(kListFold), "left", "list: fold the row (or go to its parent)"},
        {std::string(kListUnfold), "right", "list: unfold the row (or go to its first child)"},
        {std::string(kListSelect), "enter", "list: choose the row"},
        {std::string(kListFind), "/", "list: open its finder (search and filter)"},
        {std::string(kListNextControl), "tab", "list: to the next filter control"},
        {std::string(kListToggleControl), "space", "list: flip or open the filter control"},
    };
}

// --- The model --------------------------------------------------------------

// A fetch's answer, as the worker hands it back.
struct ListModel::Landed {
    std::uint64_t epoch = 0;
    std::uint64_t seq = 0;
    std::string parent_id;
    bool append = false;
    std::optional<ListPage> page;
    std::string error;
};

// Where answers wait for the UI thread. Shared with every job in flight, so
// a model destroyed mid-fetch leaves its jobs a box to drop into.
struct ListModel::Inbox {
    std::mutex mtx;
    std::vector<Landed> landed;
};

ListModel::ListModel(std::shared_ptr<ListDataSource> source, Options options)
    : source_(std::move(source)), options_(std::move(options)),
      inbox_(std::make_shared<Inbox>()) {
    if (options_.page_size <= 0) options_.page_size = kListPageSize;
    memory_.filter = DefaultFilterState(options_.filters);
}

ListModel::~ListModel() = default;

bool ListModel::Pump() {
    bool changed = false;
    if (!started_) {
        // The first fetch waits for the first frame: a view is built at
        // registration, before its data path answers.
        started_ = true;
        seen_generation_ = source_ ? source_->Generation() : 0;
        Rebuild();
        changed = true;
    }
    for (int round = 0; round < kListPumpRounds; ++round) {
        if (source_ != nullptr) {
            const std::uint64_t generation = source_->Generation();
            if (generation != seen_generation_) {
                seen_generation_ = generation;
                Refresh();
                changed = true;
            }
        }
        std::vector<Landed> landed;
        {
            std::lock_guard<std::mutex> lock(inbox_->mtx);
            landed.swap(inbox_->landed);
        }
        if (landed.empty()) break;
        for (auto& page : landed) Apply(std::move(page));
        // May ask for more (an unfolded row's children): a source in memory
        // answers inside this call, for the next round to apply.
        Rebuild();
        changed = true;
    }
    return changed;
}

// --- scope ---

void ListModel::SetScope(const std::string& key) {
    if (key == scope_) return;
    remembered_[scope_] = Memory();
    // What the top level holds -- unless nothing has landed yet (left while
    // its restore, or a failed fetch, was all there was): then the count it
    // was asked for stands.
    if (const auto top = nodes_.find(""); top != nodes_.end() && !top->second.rows.empty()) {
        remembered_[scope_].top_rows = static_cast<int>(top->second.rows.size());
    } else if (restore_rows_ > 0) {
        remembered_[scope_].top_rows = restore_rows_;
    }
    const auto touch = [this](const std::string& scope) {
        recency_.erase(std::remove(recency_.begin(), recency_.end(), scope), recency_.end());
        recency_.push_back(scope);
    };
    touch(scope_);
    scope_ = key;
    touch(scope_);
    if (const auto it = remembered_.find(key); it != remembered_.end()) {
        memory_ = it->second;
    } else {
        memory_ = ListMemory{};
        memory_.filter = DefaultFilterState(options_.filters);
    }
    // Oldest first, never the one just entered.
    while (remembered_.size() > kListMemoryScopes && recency_.size() > 1) {
        remembered_.erase(recency_.front());
        recency_.erase(recency_.begin());
    }
    selected_ = -1;
    // Back where it was: as many rows as it held, so a cursor (and the
    // scroll) past the first page have their row to come back to.
    restore_rows_ = memory_.top_rows;
    Restart();
}

ListMemory ListModel::Memory() const { return memory_; }

// --- filters ---

void ListModel::SetText(const std::string& text) {
    if (memory_.filter.text == text) return;
    memory_.filter.text = text;
    Restart();
}

void ListModel::SetToggle(const std::string& toggle_id, bool on) {
    const bool unchanged = memory_.filter.IsOn(toggle_id) == on;
    memory_.filter.toggles[toggle_id] = on;
    if (!unchanged) Restart();
}

void ListModel::FlipToggle(const std::string& toggle_id) {
    SetToggle(toggle_id, !memory_.filter.IsOn(toggle_id));
}

void ListModel::SetChoice(const std::string& filter_id, const std::string& choice_id) {
    if (memory_.filter.ChoiceOf(filter_id) == choice_id) return;
    memory_.filter.choices[filter_id] = choice_id;
    Restart();
}

void ListModel::StepChoice(const std::string& filter_id, int direction) {
    for (const auto& filter : options_.filters) {
        if (filter.kind != ListFilterKind::Choice || filter.id != filter_id ||
            filter.choices.empty()) {
            continue;
        }
        const std::string current = memory_.filter.ChoiceOf(filter_id);
        const int count = static_cast<int>(filter.choices.size());
        // -1 when the current choice is not listed (gone from the list):
        // forward then lands on the first, back on the last.
        int at = -1;
        for (int i = 0; i < count; ++i) {
            if (filter.choices[static_cast<std::size_t>(i)].id == current) at = i;
        }
        const int step = direction < 0 ? -1 : 1;
        const int next = at < 0 ? (step > 0 ? 0 : count - 1) : (at + step + count) % count;
        SetChoice(filter_id, filter.choices[static_cast<std::size_t>(next)].id);
        return;
    }
}

void ListModel::SetChoices(const std::string& filter_id, std::vector<ListChoice> choices) {
    for (auto& filter : options_.filters) {
        if (filter.kind != ListFilterKind::Choice || filter.id != filter_id) continue;
        // In place: a kit holds pointers to the filters, never to choices.
        filter.choices = std::move(choices);
        const auto holds = [&filter](const std::string& choice) {
            return std::any_of(filter.choices.begin(), filter.choices.end(),
                               [&choice](const ListChoice& c) { return c.id == choice; });
        };
        const std::string first = filter.choices.empty() ? std::string() : filter.choices.front().id;
        for (auto& [scope, memory] : remembered_) {
            if (!holds(memory.filter.ChoiceOf(filter_id))) memory.filter.choices[filter_id] = first;
        }
        if (!holds(memory_.filter.ChoiceOf(filter_id))) SetChoice(filter_id, first);
        return;
    }
}

void ListModel::Reload() {
    if (!started_) return;
    Refresh();
}

// --- what is shown ---

const ListRow* ListModel::SelectedRow() const {
    if (selected_ < 0 || selected_ >= static_cast<int>(lines_.size())) return nullptr;
    const Line& line = lines_[static_cast<std::size_t>(selected_)];
    return line.kind == Line::Kind::Row ? &line.row : nullptr;
}

bool ListModel::Loaded() const {
    const auto it = nodes_.find("");
    if (it == nodes_.end()) return false;
    return it->second.landed;
}

bool ListModel::Loading() const {
    const auto it = nodes_.find("");
    return it != nodes_.end() && it->second.loading;
}

const std::string& ListModel::Error() const {
    static const std::string kNone;
    const auto it = nodes_.find("");
    return it == nodes_.end() ? kNone : it->second.error;
}

// --- navigation ---

int ListModel::FirstSelectable(int from, int step) const {
    for (int i = from; i >= 0 && i < static_cast<int>(lines_.size()); i += step) {
        const Line& line = lines_[static_cast<std::size_t>(i)];
        if (line.kind == Line::Kind::Row && line.row.selectable) return i;
    }
    return -1;
}

void ListModel::Anchor() {
    if (const ListRow* row = SelectedRow()) memory_.selected_id = row->id;
}

void ListModel::Move(int delta) {
    if (selected_ < 0) {
        selected_ = FirstSelectable(0, 1);
        // Nothing selectable loaded (a page of notes): down asks for the
        // page behind them, or nothing could be reached from the keyboard.
        if (selected_ < 0 && delta > 0 && FetchAfter(-1)) {
            Pump();
            // The Pump's rebuild may have put the cursor back on its
            // remembered row: kept, not moved to the first.
            if (selected_ < 0) selected_ = FirstSelectable(0, 1);
        }
        Anchor();
        return;
    }
    const int step = delta < 0 ? -1 : 1;
    int target = selected_;
    for (int i = 0; i < std::abs(delta); ++i) {
        int next = FirstSelectable(target + step, step);
        // A node's "more" before the next row (the last loaded child of an
        // unfolded node, its parent's sibling below): its page, and on into
        // it once it lands (a source in memory: at once) -- not past it.
        if (step > 0 && FetchAfter(target)) {
            selected_ = target;
            Anchor();
            Pump();
            target = selected_;
            // Not landed yet (a worker's page): stay, the next key goes on
            // into it -- stepping on would pass it for the row below.
            // Past rows it cannot rest on, as FetchAfter looks.
            auto after = static_cast<std::size_t>(target) + 1;
            while (after < lines_.size() && lines_[after].kind == Line::Kind::Row &&
                   !lines_[after].row.selectable) {
                ++after;
            }
            if (after < lines_.size() && lines_[after].kind != Line::Kind::Row) break;
            next = FirstSelectable(target + step, step);
        }
        if (next < 0) break;
        target = next;
    }
    selected_ = target;
    Anchor();
}

bool ListModel::FetchAfter(int index) {
    // The first line after `index` the cursor could not rest on that is a
    // node's "more" -- past rows it cannot rest on either (a group label
    // before it blocked the page for good).
    for (int i = index + 1; i < static_cast<int>(lines_.size()); ++i) {
        const Line& line = lines_[static_cast<std::size_t>(i)];
        if (line.kind == Line::Kind::Row && line.row.selectable) return false;
        // A page on its way: wait for it, not past it to a sibling (or an
        // ancestor's next page).
        if (line.kind == Line::Kind::Loading) return true;
        if (line.kind == Line::Kind::More) {
            Request(line.parent_id, /*append=*/true, options_.page_size);
            Rebuild();
            return true;
        }
    }
    return false;
}

void ListModel::MoveToFirst() {
    if (const int first = FirstSelectable(0, 1); first >= 0) selected_ = first;
    Anchor();
}

void ListModel::MoveToLast() {
    if (const int last = FirstSelectable(static_cast<int>(lines_.size()) - 1, -1); last >= 0) {
        selected_ = last;
    }
    Anchor();
}

void ListModel::Page(int direction) {
    Move((direction < 0 ? -1 : 1) * std::max(1, last_height_ - 1));
}

bool ListModel::SelectLine(int index) {
    if (index < 0 || index >= static_cast<int>(lines_.size())) return false;
    const Line& line = lines_[static_cast<std::size_t>(index)];
    if (line.kind == Line::Kind::More) {
        // A click on "more" fetches it now.
        Request(line.parent_id, /*append=*/true, options_.page_size);
        Rebuild();
        return false;
    }
    if (line.kind != Line::Kind::Row || !line.row.selectable) return false;
    selected_ = index;
    Anchor();
    return true;
}

bool ListModel::SelectId(const std::string& id) {
    for (int i = 0; i < static_cast<int>(lines_.size()); ++i) {
        const Line& line = lines_[static_cast<std::size_t>(i)];
        if (line.kind == Line::Kind::Row && line.row.selectable && line.row.id == id) {
            selected_ = i;
            Anchor();
            return true;
        }
    }
    // Not loaded (yet): remembered, so the row takes the cursor if it lands.
    memory_.selected_id = id;
    return false;
}

void ListModel::Fold() {
    if (selected_ < 0) return;
    const Line line = lines_[static_cast<std::size_t>(selected_)];
    if (line.kind != Line::Kind::Row) return;
    if (line.unfolded) {
        Close(line.row);
        Rebuild();
        return;
    }
    if (line.parent_id.empty()) return;
    for (int i = selected_ - 1; i >= 0; --i) {
        const Line& up = lines_[static_cast<std::size_t>(i)];
        if (up.kind == Line::Kind::Row && up.row.id == line.parent_id) {
            if (up.row.selectable) {
                selected_ = i;
                Anchor();
            }
            return;
        }
    }
}

void ListModel::Unfold() {
    if (selected_ < 0) return;
    const Line line = lines_[static_cast<std::size_t>(selected_)];
    if (line.kind != Line::Kind::Row || !line.row.has_children) return;
    if (!line.unfolded) {
        Open(line.row.id);
        Rebuild();
        return;
    }
    const int next = selected_ + 1;
    if (next < static_cast<int>(lines_.size())) {
        const Line& child = lines_[static_cast<std::size_t>(next)];
        if (child.kind == Line::Kind::Row && child.parent_id == line.row.id &&
            child.row.selectable) {
            selected_ = next;
            Anchor();
        }
    }
}

void ListModel::FlipFold(const std::string& id) {
    const auto line = std::find_if(lines_.begin(), lines_.end(), [&id](const Line& l) {
        return l.kind == Line::Kind::Row && l.row.id == id;
    });
    if (line != lines_.end() && line->unfolded) {
        Close(line->row);
    } else if (line != lines_.end() || memory_.unfolded.erase(id) == 0) {
        // Not drawn yet (its page has not landed): the user's word, kept.
        Open(id);
    }
    Rebuild();
}

void ListModel::Open(const std::string& id) {
    memory_.unfolded.insert(id);
    memory_.folded.erase(id);
    // Its first page failed: opening it again asks again (Rebuild requests
    // a node it does not hold). Only a full refresh retried it.
    if (const auto it = nodes_.find(id); it != nodes_.end() && !it->second.error.empty() &&
                                         it->second.rows.empty() && !it->second.loading) {
        nodes_.erase(it);
    }
}

void ListModel::Close(const ListRow& row) {
    memory_.unfolded.erase(row.id);
    // Kept whatever the row says now: should it come to open by default
    // later, the user's fold still holds.
    memory_.folded.insert(row.id);
}

bool ListModel::IsOpen(const ListRow& row) const {
    if (memory_.folded.count(row.id) != 0) return false;
    return row.open_by_default || memory_.unfolded.count(row.id) != 0;
}

// --- virtualization ---

ListModel::Window ListModel::Viewport(int height) {
    height = std::max(1, height);
    last_height_ = height;
    const auto lay_out = [this, height] {
        const int size = static_cast<int>(lines_.size());
        int scroll = memory_.scroll;
        if (selected_ >= 0) {
            if (selected_ < scroll) scroll = selected_;
            if (selected_ >= scroll + height) scroll = selected_ - height + 1;
        }
        scroll = std::clamp(scroll, 0, std::max(0, size - height));
        // Kept as remembered until the top level's rows land: clamped to the
        // placeholder (or an error) line, a scope's scroll was lost on every
        // return.
        if (const auto top = nodes_.find("");
            top != nodes_.end() && top->second.landed && !top->second.rows.empty()) {
            memory_.scroll = scroll;
        }
        return Window{scroll, std::min(height, size - scroll)};
    };
    // A More line in view asks for its page -- not after its node's last
    // fetch failed, which a key or a click retries, never every frame. A
    // source in memory answers at once, which changes the lines, so the
    // window is laid out again (bounded, like Pump) and returned as the
    // lines now stand.
    for (int round = 0; round < kListPumpRounds; ++round) {
        const Window window = lay_out();
        bool asked = false;
        for (int i = window.first; i < window.first + window.count; ++i) {
            const Line& line = lines_[static_cast<std::size_t>(i)];
            if (line.kind != Line::Kind::More) continue;
            const auto node = nodes_.find(line.parent_id);
            if (node != nodes_.end() && !node->second.error.empty()) continue;
            Request(line.parent_id, /*append=*/true, options_.page_size);
            asked = true;
        }
        if (!asked) break;
        Rebuild();
        if (!Pump()) break;
    }
    return lay_out();
}

// --- loading ---

void ListModel::Restart() {
    ++epoch_;
    nodes_.clear();
    if (started_) Rebuild();
}

void ListModel::Refresh() {
    // Every node a line shows is fetched again from its first page, as many
    // rows as it holds now, so the list neither shrinks nor jumps; a node
    // out of view is dropped and fetched again when it is shown.
    std::set<std::string> shown{""};
    for (const auto& line : lines_) {
        if (line.kind == Line::Kind::Row && line.unfolded) shown.insert(line.row.id);
    }
    for (auto it = nodes_.begin(); it != nodes_.end();) {
        if (shown.count(it->first) == 0) {
            it = nodes_.erase(it);
            continue;
        }
        int limit = std::max(options_.page_size, static_cast<int>(it->second.rows.size()));
        if (it->first.empty()) limit = std::max(limit, restore_rows_);   // a restore in flight
        const std::string parent = it->first;
        ++it;
        Request(parent, /*append=*/false, limit);
    }
    Rebuild();
}

void ListModel::Request(const std::string& parent_id, bool append, int limit) {
    Node& node = nodes_[parent_id];
    // One "more" at a time per node; a first page or a refetch supersedes
    // whatever is in flight (its answer is dropped by seq).
    if (append && (node.loading || node.cursor.empty())) return;
    node.loading = true;
    node.appending = append;
    node.requested = true;
    node.error.clear();   // a retry: its own answer says how it went
    // Model-wide, not per node: a node dropped and made again (Refresh,
    // a fold) must not take an answer meant for its old self.
    const std::uint64_t seq = ++next_seq_;
    node.seq = seq;

    ListPageRequest request{memory_.filter, parent_id, append ? node.cursor : std::string(), limit};
    std::weak_ptr<Inbox> inbox = inbox_;
    auto source = source_;
    const std::uint64_t epoch = epoch_;
    const bool posted = static_cast<bool>(options_.post);
    auto redraw = posted ? options_.redraw : std::function<void()>();
    auto job = [source, request = std::move(request), inbox, epoch, seq, append,
                redraw = std::move(redraw)] {
        Landed landed;
        landed.epoch = epoch;
        landed.seq = seq;
        landed.parent_id = request.parent_id;
        landed.append = append;
        if (source == nullptr) {
            landed.error = "the list has no source";
        } else {
            // The source is the view's code: a throw is this page's failure,
            // never the worker's (or, run inline, the UI thread's).
            try {
                landed.page = source->Fetch(request, landed.error);
            } catch (const std::exception& error) {
                landed.page.reset();
                landed.error = error.what();
            } catch (...) {
                landed.page.reset();
                landed.error = "the list's source failed";
            }
            if (!landed.page && landed.error.empty()) landed.error = "could not load the list";
        }
        if (auto box = inbox.lock()) {
            std::lock_guard<std::mutex> lock(box->mtx);
            box->landed.push_back(std::move(landed));
        } else {
            return;   // the model is gone: nothing to draw
        }
        if (redraw) redraw();
    };
    if (posted) {
        options_.post(std::move(job));
    } else {
        job();
    }
}

void ListModel::Apply(Landed landed) {
    if (landed.epoch != epoch_) return;   // fetched for a filter state since left
    const auto it = nodes_.find(landed.parent_id);
    if (it == nodes_.end()) return;
    Node& node = it->second;
    if (landed.seq != node.seq) return;   // superseded by a later request
    node.loading = false;
    node.appending = false;
    if (!landed.page) {
        // A failed refetch keeps what was shown; the error says it is stale.
        node.error = landed.error;
        node.landed = true;
        return;
    }
    node.error.clear();
    node.landed = true;
    node.cursor = landed.page->next_cursor;
    // The top level's rows, the restore's or a later fetch's: the restore is
    // over (held till now, a Refresh or a retry before it landed asked one
    // page, and the rows past it were gone).
    if (landed.parent_id.empty()) restore_rows_ = 0;
    if (!landed.append) {
        node.rows = std::move(landed.page->rows);
        return;
    }
    // A row the server moved between pages arrives twice: kept once, where
    // it was first seen.
    std::unordered_set<std::string> have;
    for (const auto& row : node.rows) have.insert(row.id);
    for (auto& row : landed.page->rows) {
        if (have.insert(row.id).second) node.rows.push_back(std::move(row));
    }
}

void ListModel::AppendNode(const std::string& parent_id, int depth,
                           std::set<std::string>& path) {
    if (nodes_.count(parent_id) == 0 || !nodes_[parent_id].requested) {
        int limit = options_.page_size;
        if (parent_id.empty()) limit = std::max(limit, restore_rows_);
        Request(parent_id, /*append=*/false, limit);
    }
    const Node& node = nodes_[parent_id];
    for (const auto& row : node.rows) {
        Line line;
        line.kind = Line::Kind::Row;
        line.row = row;
        line.parent_id = parent_id;
        line.depth = depth;
        // A row answered as its own ancestor is shown, never opened (no
        // endless tree), nor one past the depth cap.
        const bool openable = row.has_children && depth + 1 < kListMaxDepth &&
                              path.count(row.id) == 0;
        line.unfolded = openable && IsOpen(row);
        lines_.push_back(std::move(line));
        if (lines_.back().unfolded) {
            path.insert(row.id);
            AppendNode(row.id, depth + 1, path);
            path.erase(row.id);
        }
    }
    Line tail;
    tail.parent_id = parent_id;
    tail.depth = depth;
    if (!node.error.empty()) {
        tail.kind = Line::Kind::Error;
        tail.error = node.error;
        lines_.push_back(tail);
        // A failed next page keeps its cursor: "more" stays, for a key or a
        // click to try again.
        if (node.cursor.empty() || node.loading) return;
        tail.kind = Line::Kind::More;
        tail.error.clear();
    } else if (node.loading && (node.rows.empty() || node.appending)) {
        tail.kind = Line::Kind::Loading;
    } else if (!node.cursor.empty()) {
        tail.kind = Line::Kind::More;
    } else {
        return;
    }
    // The top level's empty first answer is said by the kit (Loaded and no
    // lines), not by a line.
    lines_.push_back(std::move(tail));
}

void ListModel::Rebuild() {
    const int previous = selected_;
    lines_.clear();
    std::set<std::string> path;
    AppendNode("", 0, path);
    selected_ = -1;
    if (!memory_.selected_id.empty()) {
        for (int i = 0; i < static_cast<int>(lines_.size()); ++i) {
            const Line& line = lines_[static_cast<std::size_t>(i)];
            if (line.kind == Line::Kind::Row && line.row.selectable &&
                line.row.id == memory_.selected_id) {
                selected_ = i;
                break;
            }
        }
    }
    if (selected_ < 0) {
        // The cursor's row is gone (filtered out, folded away, not loaded
        // yet): the row now where it was, else the nearest one above. The
        // remembered id stays until the user moves the cursor, so the row
        // takes it back when it lands or returns: re-anchored on the
        // stand-in, a SelectId of an unloaded row and a filtered-out row
        // were both lost at the next page landing or fold.
        const int from = std::clamp(previous, 0, std::max(0, static_cast<int>(lines_.size()) - 1));
        selected_ = FirstSelectable(from, 1);
        if (selected_ < 0) selected_ = FirstSelectable(from, -1);
        if (selected_ >= 0 && memory_.selected_id.empty()) Anchor();
    }
}

}  // namespace minimal::client
