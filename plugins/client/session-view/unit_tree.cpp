#include "unit_tree.hpp"

#include "minimal/client/sdk/member_path.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <map>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/box.hpp>
#include <nlohmann/json.hpp>

#include "minimal/client/sdk/picker_model.hpp"
#include "minimal/client/sdk/utf8.hpp"
#include "policy.hpp"
#include "session_rows.hpp"

namespace minimal::session_view {

namespace {

using client::ListFilter;
using client::ListFilterKind;
using client::ListFilterState;
using client::ListRow;

ListRow NoteRow(const std::string& id, std::string text) {
    MemberItem item;
    item.kind = MemberItem::Kind::Note;
    item.note = std::move(text);
    ListRow row;
    row.id = "note:" + id;
    row.selectable = false;
    row.item = std::make_shared<const MemberItem>(std::move(item));
    return row;
}

// What every surface calls a session that has no name yet (the tab bar, the
// status bar): the tree's root reads the same as its tab.
constexpr std::string_view kUnnamedRootTitle = plugins::kUnnamedSessionLabel;

// The row with its preset while the title still fits whole beside it, the
// row without it while it does not: in a 32-column side column a preset and
// a cost left a title 7 columns, too few to tell siblings apart. Decided in
// the layout pass, the one that knows the width -- the requirement is the
// narrow row's, so the choice moves nothing around it.
class TitleFirstNode : public ftxui::Node {
public:
    TitleFirstNode(ftxui::Element full, ftxui::Element narrow)
        : ftxui::Node({std::move(full), std::move(narrow)}) {}

    void ComputeRequirement() override {
        children_[0]->ComputeRequirement();
        children_[1]->ComputeRequirement();
        requirement_ = children_[1]->requirement();
    }

    void SetBox(ftxui::Box box) override {
        ftxui::Node::SetBox(box);
        full_ = children_[0]->requirement().min_x <= box.x_max - box.x_min + 1;
        Chosen().SetBox(box);
    }

    void Check(Status* status) override { Chosen().Check(status); }
    void Select(ftxui::Selection& selection) override { Chosen().Select(selection); }
    std::string GetSelectedContent(ftxui::Selection& selection) override {
        return Chosen().GetSelectedContent(selection);
    }
    void Render(ftxui::Screen& screen) override { Chosen().Render(screen); }

private:
    ftxui::Node& Chosen() const { return *children_[full_ ? 0 : 1]; }

    bool full_ = true;
};

std::string IdHead(const std::string& session_id) {
    return session_id.size() > kUnnamedSessionIdPrefixChars
               ? session_id.substr(0, kUnnamedSessionIdPrefixChars)
               : session_id;
}

MemberLive LiveOfWord(const std::string& word, MemberLive otherwise) {
    if (word == "waiting") return MemberLive::kWaiting;
    if (word == "running") return MemberLive::kRunning;
    if (word == "idle") return MemberLive::kIdle;
    if (word == "done") return MemberLive::kDone;
    if (word == "gone") return MemberLive::kStored;
    return otherwise;   // "unknown": announced, nothing heard since
}

bool IsLiveWord(const std::string& word) { return word != "done" && word != "gone"; }

// Moves `query` past `cursor` (the keyset the server pages by).
void Continue(plugins::ClientApi::SessionQuery& query, const v1::SessionCursor& cursor) {
    query.before_updated_at = cursor.updated_at_unix_ms();
    query.before_id = cursor.session_id();
}

// Whether a page's next_cursor moves on: past the cursor the query asked
// with, in the server's (updated_at DESC, id ASC) order, after a non-empty
// page. Anything else -- the same cursor again, one behind it, a cursor after
// an empty page -- would have "more" fetch the same rows forever: the
// listing ends there instead.
bool CursorAdvances(const plugins::ClientApi::SessionQuery& query, const v1::SessionCursor& next,
                    bool page_empty) {
    if (page_empty) return false;
    if (!query.before_updated_at || !query.before_id) return true;
    if (next.updated_at_unix_ms() != *query.before_updated_at) {
        return next.updated_at_unix_ms() < *query.before_updated_at;
    }
    return next.session_id() > *query.before_id;
}

}  // namespace

// --- filters and keys --------------------------------------------------------

namespace {

ListFilter StatusFilter() {
    ListFilter status;
    status.kind = ListFilterKind::Toggles;
    status.id = kStatusFilter;   // no label: the chips say what they are
    status.toggles = {{kWaitingToggle, "needs you", kWaitingAction, true, "you"},
                      {kRunningToggle, "running", kRunningAction, true, "run"},
                      {kFailedToggle, "failed", kFailedAction, true, "fail"},
                      {kDoneToggle, "done", kDoneAction, true, "done"}};
    return status;
}

ListFilter PresetFilter() {
    ListFilter preset;
    preset.kind = ListFilterKind::Choice;
    preset.id = kPresetFilter;
    preset.label = "preset";
    // The server's presets join when they arrive (UnitTree::ApplyPresets).
    preset.choices = {{kAnyPreset, "any"}};
    preset.action = kPresetAction;
    return preset;
}

std::vector<plugins::DeclaredAction> FilterActions() {
    // ctrl+letters: one key each in the panel and in the finder alike (the
    // finder's text takes the printable ones). None is a word motion, and
    // none is ctrl+n / ctrl+p, which lists elsewhere step with.
    return {
        {kWaitingAction, "ctrl+a", "members: show / hide those waiting on you"},
        {kRunningAction, "ctrl+r", "members: show / hide running ones"},
        {kFailedAction, "ctrl+f", "members: show / hide failed ones"},
        {kDoneAction, "ctrl+d", "members: show / hide finished ones"},
        {kPresetAction, "ctrl+g", "members: the next preset to show"},
    };
}

}  // namespace

std::vector<ListFilter> TreeFilters() { return {StatusFilter(), PresetFilter()}; }

std::vector<ListFilter> FinderFilters() {
    ListFilter text;
    text.kind = ListFilterKind::Text;
    text.id = kTextFilter;
    return {StatusFilter(), PresetFilter(), std::move(text)};
}

std::vector<plugins::DeclaredAction> TreeActions() {
    auto actions = client::ListActions();
    for (auto& action : FilterActions()) actions.push_back(std::move(action));
    // Never a printable key: one of those gives the keyboard back to the
    // prompt, typed there. alt+w is member.pop_out's own key: here it pops
    // the cursor's run out rather than the shown one.
    actions.push_back({kPopOutAction, "alt+w", "members: the run under the cursor into its own tab"});
    actions.push_back({kStopAction, "ctrl+x", "members: interrupt the run under the cursor"});
    actions.push_back({kTerminateAction, "ctrl+alt+x",
                       "members: end the run under the cursor (press twice)"});
    return actions;
}

std::vector<plugins::DeclaredAction> FinderActions() {
    auto actions = client::ListActions();
    for (auto& action : FilterActions()) actions.push_back(std::move(action));
    return actions;
}

// --- the unit ----------------------------------------------------------------

UnitScope FocusedScope(const plugins::TabActivitySnapshot& activity) {
    UnitScope scope;
    for (const auto& tab : activity.tabs) {
        if (!tab.focused) continue;
        if (tab.unit_id.empty()) return scope;   // no session yet
        scope.kind = tab.unit_kind;
        scope.unit_id = tab.unit_id;
        scope.title = tab.display_name;
        scope.shown = tab.session_id;
        scope.members = tab.unit_members;
        return scope;
    }
    return scope;
}

std::set<std::string> OpenNodes(const UnitScope& scope) {
    std::map<std::string, const plugins::UnitMember*> by_id;
    for (const auto& member : scope.members) by_id[member.session_id] = &member;
    std::set<std::string> open;
    for (const auto& member : scope.members) {
        if (!IsLiveWord(member.state)) continue;
        // Every launcher above it, as far as the live set knows them.
        std::string up = member.launched_by;
        while (!up.empty() && open.insert(up).second) {
            const auto it = by_id.find(up);
            if (it == by_id.end()) break;
            up = it->second->launched_by;
        }
    }
    return open;
}

// --- rows --------------------------------------------------------------------

MemberItem ItemOf(const v1::SessionSummary& session) {
    MemberItem item;
    item.session_id = session.session_id();
    item.title = client::StripControlChars(session.name());
    // Unnamed: a root reads as its tab does, anything under one by its id
    // -- a run group's member too: depth 0 with no launcher, but one of
    // siblings the root label would make indistinguishable.
    if (item.title.empty()) {
        item.title = session.depth() == 0 && session.launched_by_session_id().empty() &&
                             session.group_id().empty()
                         ? std::string(kUnnamedRootTitle)
                         : IdHead(session.session_id());
    }
    item.preset = client::StripControlChars(session.agent_preset());
    switch (session.live_state()) {
        case v1::SESSION_LIVE_STATE_WAITING: item.live = MemberLive::kWaiting; break;
        case v1::SESSION_LIVE_STATE_RUNNING: item.live = MemberLive::kRunning; break;
        case v1::SESSION_LIVE_STATE_IDLE: item.live = MemberLive::kIdle; break;
        case v1::SESSION_LIVE_STATE_ENDED: item.live = MemberLive::kDone; break;
        case v1::SESSION_LIVE_STATE_NOT_LIVE: item.live = MemberLive::kStored; break;
        default:
            // A server older (UNSPECIFIED) or newer than this client: its
            // liveness says what it can.
            item.live = session.is_live() ? MemberLive::kRunning : MemberLive::kStored;
            break;
    }
    if (item.live == MemberLive::kWaiting) {
        item.prompt_kind = client::StripControlChars(session.pending_prompt_kind());
    }
    const auto& outcome = session.outcome();
    if (!outcome.failure().empty()) {
        item.outcome = MemberOutcome::kFailed;
    } else if (outcome.stop_reason() == "end_turn") {
        item.outcome = MemberOutcome::kDone;
    } else if (!outcome.stop_reason().empty()) {
        item.outcome = MemberOutcome::kCutOff;
    }
    // A run its launcher's process started sits at the top of a unit of
    // its own; a child session is under its unit's top.
    // (core's rule, UnitIndex::OnListed). A group's members are such runs
    // too -- and the group's work.
    item.run = !session.launched_by_session_id().empty() && session.depth() == 0 &&
               session.root_session_id().empty() && session.group_id().empty();
    item.updated_at_unix_ms = session.updated_at_unix_ms();
    item.created_at_unix_ms = session.created_at_unix_ms();
    return item;
}

void Overlay(MemberItem& item, const plugins::UnitMember& live) {
    item.live = LiveOfWord(live.state, item.live);
    if (item.live != MemberLive::kWaiting) item.prompt_kind.clear();
    if (live.failed) item.outcome = MemberOutcome::kFailed;
    // The store's name wins; the live title (a launch's task) stands in.
    if (item.title == IdHead(item.session_id) || item.title == kUnnamedRootTitle) {
        if (std::string title = client::StripControlChars(live.title); !title.empty()) {
            item.title = std::move(title);
        }
    }
    item.run = item.run || live.run;
}

const char* ToggleOf(const MemberItem& item) {
    switch (item.live) {
        case MemberLive::kWaiting: return kWaitingToggle;
        case MemberLive::kRunning:
        case MemberLive::kIdle: return kRunningToggle;
        case MemberLive::kDone:
        case MemberLive::kStored: break;
    }
    return item.outcome == MemberOutcome::kFailed ? kFailedToggle : kDoneToggle;
}

int LiveRank(MemberLive live) {
    switch (live) {
        case MemberLive::kWaiting: return 0;
        case MemberLive::kRunning: return 1;
        case MemberLive::kIdle: return 2;
        case MemberLive::kDone: return 3;
        case MemberLive::kStored: return 4;
    }
    return 4;
}

bool Passes(const MemberItem& item, const ListFilterState& filter, const std::string& lowered_text) {
    if (item.kind != MemberItem::Kind::Member) return true;
    if (!filter.IsOn(ToggleOf(item))) return false;
    return client::MatchesFilter(lowered_text, {item.title, item.preset, item.session_id});
}

QueryPlan PlanFor(const ListFilterState& filter) {
    QueryPlan plan;
    const bool waiting = filter.IsOn(kWaitingToggle);
    const bool running = filter.IsOn(kRunningToggle);
    const bool failed = filter.IsOn(kFailedToggle);
    const bool done = filter.IsOn(kDoneToggle);
    if (waiting) plan.live.push_back(v1::SESSION_LIVE_STATE_WAITING);
    if (running) {
        plan.live.push_back(v1::SESSION_LIVE_STATE_RUNNING);
        plan.live.push_back(v1::SESSION_LIVE_STATE_IDLE);
    }
    // Finished but still open: done or failed by its outcome, sorted out
    // here (the live query takes no outcome filter -- it would drop the
    // running ones whose last turn failed).
    if (failed || done) plan.live.push_back(v1::SESSION_LIVE_STATE_ENDED);
    plan.stored = failed || done;
    if (failed != done) {
        if (failed) {
            plan.outcomes = {v1::SESSION_OUTCOME_FAILED};
        } else {
            plan.outcomes = {v1::SESSION_OUTCOME_NONE, v1::SESSION_OUTCOME_DONE,
                             v1::SESSION_OUTCOME_CUT_OFF};
        }
    }
    if (const std::string preset = filter.ChoiceOf(kPresetFilter); !preset.empty()) {
        plan.presets = {preset};
    }
    return plan;
}

bool IsTree(const ListFilterState& filter) {
    return filter.text.empty() && filter.ChoiceOf(kPresetFilter).empty() &&
           filter.IsOn(kWaitingToggle) && filter.IsOn(kRunningToggle) &&
           filter.IsOn(kFailedToggle) && filter.IsOn(kDoneToggle);
}

std::string EncodeCursor(const v1::SessionCursor& cursor) {
    return std::to_string(cursor.updated_at_unix_ms()) + ":" + cursor.session_id();
}

std::optional<v1::SessionCursor> DecodeCursor(const std::string& cursor) {
    const auto colon = cursor.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= cursor.size()) return std::nullopt;
    std::int64_t updated = 0;
    const auto [end, error] = std::from_chars(cursor.data(), cursor.data() + colon, updated);
    if (error != std::errc() || end != cursor.data() + colon) return std::nullopt;
    v1::SessionCursor out;
    out.set_updated_at_unix_ms(updated);
    out.set_session_id(cursor.substr(colon + 1));
    return out;
}

// --- the cost column -------------------------------------------------------------

std::map<std::string, MemberCost> ParseCosts(const std::string& reply) {
    std::map<std::string, MemberCost> out;
    // Another plugin's JSON, read on a worker: whatever its shape, it never
    // throws out of here.
    const auto body = nlohmann::json::parse(reply, nullptr, /*allow_exceptions=*/false);
    if (!body.is_object()) return out;
    const auto totals = body.find("totals");
    if (totals == body.end() || !totals->is_object()) return out;
    for (const auto& [id, entry] : totals->items()) {
        if (!entry.is_object()) continue;
        const auto usd = entry.find("total_cost");
        if (usd == entry.end() || !usd->is_number()) continue;
        MemberCost cost;
        cost.usd = usd->get<double>();
        if (!std::isfinite(cost.usd) || cost.usd <= 0) continue;
        const auto known = entry.find("total_cost_known");
        cost.partial = known == entry.end() || !known->is_boolean() || !known->get<bool>();
        out[id] = cost;
    }
    return out;
}

std::string CostCell(const MemberCost& cost) {
    if (!std::isfinite(cost.usd) || cost.usd <= 0) return "";
    std::ostringstream out;
    if (cost.usd < kCostCellCentFloor) {
        out << "<$0.01";
    } else {
        // Cents, then whole dollars where the cents would not fit.
        const int cents = cost.usd < kCostCellWholeDollarsFrom ? 2 : 0;
        out << '$' << std::fixed << std::setprecision(cents) << cost.usd;
    }
    if (cost.partial) out << '+';
    return out.str();
}

void FetchCosts(plugins::ClientApi& api, const std::vector<MemberItem*>& items) {
    // A page past one call's ids takes several; it shows its costs whole or
    // not at all -- a column with holes would read as rows that spent
    // nothing. The first failure (no cost-tracker, most often) stops it.
    std::map<std::string, MemberCost> costs;
    for (std::size_t from = 0; from < items.size(); from += kTreeCostIdsPerCall) {
        const std::size_t to = std::min(items.size(), from + kTreeCostIdsPerCall);
        nlohmann::json ids = nlohmann::json::array();
        for (std::size_t i = from; i < to; ++i) ids.push_back(items[i]->session_id);
        const auto reply =
            api.PluginCall(kCostPlugin, kCostMethod, nlohmann::json{{"session_ids", ids}}.dump());
        if (!reply) return;
        costs.merge(ParseCosts(*reply));
    }
    for (auto* item : items) {
        if (const auto it = costs.find(item->session_id); it != costs.end()) item->cost = it->second;
    }
}

// --- the source --------------------------------------------------------------

MemberSource::MemberSource(plugins::ClientApi* api, Mode mode) : api_(api), mode_(mode) {}

namespace {

// What a row is fetched with: a stream attaching or letting go changes
// nothing shown.
bool SameLiveSet(const std::vector<plugins::UnitMember>& a,
                 const std::vector<plugins::UnitMember>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const plugins::UnitMember& x, const plugins::UnitMember& y) {
                          return x.session_id == y.session_id && x.launched_by == y.launched_by &&
                                 x.title == y.title && x.state == y.state &&
                                 x.failed == y.failed && x.run == y.run;
                      });
}

// Whether the unit's own session reads as stored (Fetch's root row): the one
// place a stream attaching changes what is shown.
bool StoredRoot(const UnitScope& scope) {
    if (scope.members.empty() || scope.members.front().session_id != scope.unit_id) return false;
    const auto& top = scope.members.front();
    return top.state == "unknown" && !top.attached;
}

}  // namespace

void MemberSource::SetScope(UnitScope scope) {
    std::lock_guard<std::mutex> lock(mtx_);
    // The same unit's live set (or its name, the top row's) moved: what is
    // shown is stale. Another unit is the list's scope switch, which
    // refetches anyway; the shown member is drawn, not fetched.
    const bool changed = scope.unit_id == scope_.unit_id &&
                         (scope.title != scope_.title || !SameLiveSet(scope.members, scope_.members) ||
                          StoredRoot(scope) != StoredRoot(scope_));
    scope_ = std::move(scope);
    if (changed) generation_.fetch_add(1, std::memory_order_acq_rel);
}

UnitScope MemberSource::Scope() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return scope_;
}

std::uint64_t MemberSource::Generation() const {
    return generation_.load(std::memory_order_acquire);
}

ListRow MemberSource::RowOf(MemberItem item, bool has_children,
                            const std::set<std::string>& open) {
    ListRow row;
    row.id = item.session_id;
    row.has_children = has_children;
    row.open_by_default = has_children && open.count(item.session_id) != 0;
    row.item = std::make_shared<const MemberItem>(std::move(item));
    return row;
}

std::optional<client::ListPage> MemberSource::Fetch(const client::ListPageRequest& request,
                                                    std::string& error) {
    const UnitScope scope = Scope();
    client::ListPage page;
    if (scope.unit_id.empty()) {
        if (request.parent_id.empty()) {
            // Short enough for the docked column (it was cut to "(this tab
            // has no session ye"): a list row is one line.
            page.rows.push_back(NoteRow("no-session", "(no session yet)"));
        }
        return page;
    }
    const bool group = scope.kind == "group";
    const bool tree = mode_ == Mode::Tree && IsTree(request.filter);
    plugins::ClientApi::SessionQuery base;
    if (!tree) {
        // Flat: the whole unit in one listing, filtered by the server.
        if (!request.parent_id.empty()) return page;
        if (group) {
            base.group_id = scope.unit_id;
        } else {
            base.root_session_id = scope.unit_id;
        }
        return Paged(base, request, scope, false, error);
    }
    if (request.parent_id.empty() && !group) {
        // The unit's own session tops the tree: drawn from the live set,
        // always open (its runs are listed under it on demand).
        MemberItem root;
        root.session_id = scope.unit_id;
        root.root = true;
        // The tab's name for it, from the server: one row, so no newline.
        root.title = client::StripControlChars(scope.title);
        root.live = MemberLive::kIdle;
        if (!scope.members.empty() && scope.members.front().session_id == scope.unit_id) {
            const auto& top = scope.members.front();
            // Nothing heard of it and no stream: a stored view (an ended
            // root, a unit opened from the store), not a live idle one.
            if (StoredRoot(scope)) root.live = MemberLive::kStored;
            Overlay(root, top);
            if (root.title.empty()) root.title = client::StripControlChars(scope.members.front().title);
        }
        if (root.title.empty()) root.title = std::string(kUnnamedRootTitle);
        FetchCosts(*api_, {&root});
        ListRow row;
        row.id = root.session_id;
        row.has_children = true;
        row.open_by_default = true;
        row.item = std::make_shared<const MemberItem>(std::move(root));
        page.rows.push_back(std::move(row));
        return page;
    }
    if (request.parent_id.empty()) {
        base.group_id = scope.unit_id;
    } else {
        base.children_of = request.parent_id;
    }
    return Paged(base, request, scope, true, error);
}

std::optional<client::ListPage> MemberSource::Paged(
    const plugins::ClientApi::SessionQuery& base, const client::ListPageRequest& request,
    const UnitScope& scope, bool tree, std::string& error) {
    const QueryPlan plan = PlanFor(request.filter);
    const std::string text = client::ToLower(request.filter.text);
    std::map<std::string, const plugins::UnitMember*> live_set;
    for (const auto& member : scope.members) live_set[member.session_id] = &member;
    const std::set<std::string> open = tree ? OpenNodes(scope) : std::set<std::string>{};

    std::set<std::string> seen;
    std::vector<std::pair<MemberItem, bool>> taken;   // the item, whether it has children
    const auto take = [&](const v1::SessionSummary& session) {
        if (!seen.insert(session.session_id()).second) return false;
        MemberItem item = ItemOf(session);
        // The unit's own session (a flat listing has it among the rest).
        if (item.session_id == scope.unit_id) {
            item.root = true;
            item.run = false;
        }
        if (const auto it = live_set.find(item.session_id); it != live_set.end()) {
            Overlay(item, *it->second);
        }
        if (!Passes(item, request.filter, text)) return false;
        taken.emplace_back(std::move(item), tree && session.child_count() > 0);
        return true;
    };
    const auto list = [&](const plugins::ClientApi::SessionQuery& query)
        -> std::optional<v1::ListSessionsResponse> {
        std::string why;
        auto response = api_->ListSessions(query, &why);
        if (!response) error = why.empty() ? "the server did not answer" : why;
        return response;
    };

    client::ListPage page;
    // The live ones, whole, on the first page: few by the server's run
    // limits, and ranked before anything stored.
    if (request.cursor.empty() && !plan.live.empty()) {
        auto query = base;
        query.live_states = plan.live;
        query.agent_presets = plan.presets;
        query.limit = kUnitLivePageRows;
        for (int pages = 0; pages < kUnitLivePages; ++pages) {
            const auto response = list(query);
            if (!response) return std::nullopt;
            for (const auto& session : response->sessions()) take(session);
            if (!response->has_next_cursor() ||
                !CursorAdvances(query, response->next_cursor(), response->sessions().empty())) {
                break;
            }
            Continue(query, response->next_cursor());
        }
        // Within a rank, newest launched first -- not the listing's
        // last-activity order, which reshuffled running siblings with every
        // message, and which member.next/previous could not follow (core
        // steps a launcher's runs in this order, UnitIndex's
        // ChildrenInTreeOrder).
        std::stable_sort(taken.begin(), taken.end(), [](const auto& a, const auto& b) {
            if (LiveRank(a.first.live) != LiveRank(b.first.live)) {
                return LiveRank(a.first.live) < LiveRank(b.first.live);
            }
            if (a.first.created_at_unix_ms != b.first.created_at_unix_ms) {
                return a.first.created_at_unix_ms > b.first.created_at_unix_ms;
            }
            return a.first.session_id < b.first.session_id;
        });
    }
    // Then the stored ones, a page behind the cursor -- with text to match,
    // as many pages as it takes to fill one (bounded: the rest is "more").
    if (plan.stored) {
        auto query = base;
        query.live_states = {v1::SESSION_LIVE_STATE_NOT_LIVE};
        query.outcomes = plan.outcomes;
        query.agent_presets = plan.presets;
        query.limit = std::max(1, request.limit);
        if (!request.cursor.empty()) {
            const auto cursor = DecodeCursor(request.cursor);
            // Never this source's: serving the first page again would repeat
            // it under itself for good.
            if (!cursor) {
                error = "the list lost its place -- refresh it";
                return std::nullopt;
            }
            Continue(query, *cursor);
        }
        const std::size_t before = taken.size();
        for (int pages = 0; pages < kUnitTextScanPages; ++pages) {
            const auto response = list(query);
            if (!response) return std::nullopt;
            for (const auto& session : response->sessions()) take(session);
            page.next_cursor.clear();
            if (!response->has_next_cursor() ||
                !CursorAdvances(query, response->next_cursor(), response->sessions().empty())) {
                break;
            }
            page.next_cursor = EncodeCursor(response->next_cursor());
            if (text.empty() || taken.size() - before >= static_cast<std::size_t>(query.limit)) break;
            Continue(query, response->next_cursor());
        }
    }
    // The page's costs in one call, with the rows: a refetch (the live set
    // moving) fetches them again.
    std::vector<MemberItem*> items;
    items.reserve(taken.size());
    for (auto& entry : taken) items.push_back(&entry.first);
    FetchCosts(*api_, items);
    for (auto& [item, has_children] : taken) {
        page.rows.push_back(RowOf(std::move(item), has_children, open));
    }
    return page;
}

// --- the shared state ----------------------------------------------------------

UnitTree::UnitTree(plugins::ClientApi* api, plugins::HostUi* ui, plugins::HostActions* actions)
    : api_(api),
      ui_(ui),
      actions_(actions),
      tree_source_(std::make_shared<MemberSource>(api, MemberSource::Mode::Tree)),
      finder_source_(std::make_shared<MemberSource>(api, MemberSource::Mode::Finder)),
      worker_(std::make_unique<plugins::TaskWorker>("session-view: members",
                                                    [ui] { ui->RequestRedraw(); })) {
    const auto options = [this](std::vector<client::ListFilter> filters) {
        client::ListModel::Options out;
        out.filters = std::move(filters);
        out.post = [worker = worker_.get()](std::function<void()> job) { worker->Post(std::move(job)); };
        out.redraw = [ui = ui_] { ui->RequestRedraw(); };
        return out;
    };
    tree_ = std::make_shared<client::ListModel>(tree_source_, options(TreeFilters()));
    finder_ = std::make_shared<client::ListModel>(finder_source_, options(FinderFilters()));
}

UnitTree::~UnitTree() {
    // The worker first: a job in flight reads the sources.
    worker_.reset();
}

void UnitTree::FollowFocus() {
    const auto activity = ui_->Activity();
    if (activity->version != seen_activity_ || seen_activity_ == 0) {
        seen_activity_ = activity->version;
        scope_ = FocusedScope(*activity);
        // A failed ask (a server still starting, a dropped call) is not the
        // drop-down's last word: the next move of the activity asks again.
        {
            std::lock_guard<std::mutex> lock(presets_->mtx);
            if (presets_->failed) {
                presets_->failed = false;
                presets_asked_ = false;
            }
        }
        tree_source_->SetScope(scope_);
        finder_source_->SetScope(scope_);
    }
    // Each unit keeps its own filters, folds and cursor.
    tree_->SetScope(scope_.unit_id);
    finder_->SetScope(scope_.unit_id);
    if (!presets_asked_ && !scope_.unit_id.empty()) {
        presets_asked_ = true;
        worker_->Post([api = api_, presets = presets_] {
            std::string error;
            const auto response = api->ListAgentPresets(&error);
            if (!response) {   // the drop-down keeps "any" until it is asked again
                std::lock_guard<std::mutex> lock(presets->mtx);
                presets->failed = true;
                return;
            }
            std::vector<client::ListChoice> choices{{kAnyPreset, "any"}};
            for (const auto& preset : response->presets()) {
                std::string label = client::StripControlChars(
                    preset.display_name().empty() ? preset.name() : preset.display_name());
                if (client::Utf8ColumnWidth(label) > kPresetChoiceColumns) {
                    label = client::TruncateUtf8Columns(label, kPresetChoiceColumns);
                }
                choices.push_back({preset.name(), std::move(label)});
            }
            std::lock_guard<std::mutex> lock(presets->mtx);
            presets->landed = std::move(choices);
        });
    }
    ApplyPresets();
}

void UnitTree::ApplyPresets() {
    std::optional<std::vector<client::ListChoice>> landed;
    {
        std::lock_guard<std::mutex> lock(presets_->mtx);
        landed.swap(presets_->landed);
    }
    if (!landed) return;
    tree_->SetChoices(kPresetFilter, *landed);
    finder_->SetChoices(kPresetFilter, std::move(*landed));
}

std::string UnitTree::Counts() const {
    int waiting = 0;
    int running = 0;
    int failed = 0;
    for (const auto& member : scope_.members) {
        if (member.run) continue;   // another client's work
        if (member.state == "waiting") ++waiting;
        if (member.state == "running") ++running;
        if (member.failed) ++failed;
    }
    std::string out;
    const auto add = [&out](int count, const char* what) {
        if (count == 0) return;
        if (!out.empty()) out += " · ";
        out += std::to_string(count) + " " + what;
    };
    add(waiting, "waiting");
    add(running, "running");
    add(failed, "failed");
    return out;
}

plugins::ListViewSpec UnitTree::TreeSpec(const client::Theme& theme, const plugins::ActionKeys* keys) {
    plugins::ListViewSpec spec;
    spec.empty_message = "(nothing matches)";
    const client::Theme* theme_ptr = &theme;
    spec.render_row = [this, theme_ptr](const ListRow& row, const plugins::ListRowContext&) {
        return RenderRow(row, *theme_ptr, /*compact=*/true);
    };
    spec.status_line = [this] { return note_.empty() ? Counts() : note_; };
    spec.keys = keys;
    spec.ui = ui_;
    spec.compact_header = true;
    return spec;
}

plugins::ListViewSpec UnitTree::FinderSpec(const client::Theme& theme,
                                           const plugins::ActionKeys* keys) {
    plugins::ListViewSpec spec;
    spec.title = "find a run";
    spec.empty_message = "(no run matches)";
    const client::Theme* theme_ptr = &theme;
    spec.render_row = [this, theme_ptr](const ListRow& row, const plugins::ListRowContext&) {
        return RenderRow(row, *theme_ptr, /*compact=*/false);
    };
    spec.status_line = [this] { return Counts(); };
    spec.keys = keys;
    spec.ui = ui_;
    return spec;
}

void UnitTree::Select(const ListRow& row) const {
    const auto* item = client::ListItem<MemberItem>(row);
    if (item == nullptr || item->kind != MemberItem::Kind::Member || actions_ == nullptr) return;
    if (item->session_id == scope_.shown) return;   // shown already
    actions_->SelectMember(item->session_id);
}

ftxui::Element UnitTree::RenderRow(const ListRow& row, const client::Theme& theme,
                                   bool compact) const {
    using namespace ftxui;
    const auto* item = client::ListItem<MemberItem>(row);
    if (item == nullptr) return text(row.id);
    if (item->kind == MemberItem::Kind::Note) return text(item->note) | client::Muted(theme);
    // One cell of state, so titles line up: ! waits on you (the one glyph
    // that is never color alone), ● runs, ○ idle, then the outcome.
    Element glyph;
    switch (item->live) {
        case MemberLive::kWaiting:
            glyph = text("!") | color(theme.ColorFor("attention")) | bold;
            break;
        case MemberLive::kRunning:
            glyph = text("●") | color(theme.ColorFor("assistant_message")) | bold;
            break;
        case MemberLive::kIdle: glyph = text("○") | client::Muted(theme); break;
        case MemberLive::kDone:
        case MemberLive::kStored:
            switch (item->outcome) {
                case MemberOutcome::kFailed: glyph = text("✗") | color(theme.ColorFor("error")); break;
                case MemberOutcome::kDone: glyph = text("✓") | client::Muted(theme); break;
                case MemberOutcome::kCutOff: glyph = text("…") | client::Muted(theme); break;
                case MemberOutcome::kNone: glyph = text(" "); break;
            }
            break;
    }
    const bool shown = item->session_id == scope_.shown;
    const std::string cost = CostCell(item->cost);
    // The row up to its preset; built twice in the side column (with the
    // preset and without), so a lambda.
    const auto lead = [&] {
        Element title = text(item->title);
        if (shown) title = std::move(title) | bold;
        Elements parts{glyph, text(" ")};
        if (item->run) parts.push_back(text("run ") | client::Muted(theme));
        parts.push_back(std::move(title) | flex_shrink);
        // The chat's own member, said in a glyph as well as the weight.
        if (shown) parts.push_back(text(" ◂") | color(theme.ColorFor("user_message")));
        return parts;
    };
    if (compact) {
        // The title first: the preset goes before the title loses a column,
        // the cost (the figure the column lines up) stays.
        const auto finish = [&](Elements parts) {
            if (!cost.empty()) {
                parts.push_back(filler());
                parts.push_back(text(" " + cost) | client::Muted(theme));
            }
            Element row = hbox(std::move(parts));
            // A run another process started answers to its own client: dim.
            if (item->run) row = std::move(row) | client::Muted(theme);
            return row;
        };
        if (item->preset.empty()) return finish(lead());
        std::string preset = item->preset;
        if (client::Utf8ColumnWidth(preset) > kTreePresetColumns) {
            preset = client::TruncateUtf8Columns(preset, kTreePresetColumns);
        }
        Elements full = lead();
        full.push_back(text(" " + preset) | client::Muted(theme));
        return std::make_shared<TitleFirstNode>(finish(std::move(full)), finish(lead()));
    }
    Elements parts = lead();
    if (!item->preset.empty()) parts.push_back(text(" " + item->preset) | client::Muted(theme));
    std::string state;
    switch (item->live) {
        case MemberLive::kWaiting:
            state = item->prompt_kind.empty() ? "waiting" : "waiting (" + item->prompt_kind + ")";
            break;
        case MemberLive::kRunning: state = "running"; break;
        case MemberLive::kIdle: state = "idle"; break;
        case MemberLive::kDone: state = "done, open"; break;
        case MemberLive::kStored: state = "ended"; break;
    }
    parts.push_back(text("  · " + state) | client::Muted(theme));
    if (item->updated_at_unix_ms > 0) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        parts.push_back(text("  · " + RelativeAge(item->updated_at_unix_ms, now)) |
                        client::Muted(theme));
    }
    if (!cost.empty()) parts.push_back(text("  · " + cost) | client::Muted(theme));
    Element out = hbox(std::move(parts));
    // A run another process started answers to its own client: dim.
    if (item->run) out = std::move(out) | client::Muted(theme);
    return out;
}

}  // namespace minimal::session_view
