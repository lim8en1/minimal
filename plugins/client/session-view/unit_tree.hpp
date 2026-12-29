#pragma once

// The unit's member tree and its finder: one tab's unit of work -- a root
// session and the runs under it, or a run group's members -- on the SDK's
// list widget (sdk/list_model.hpp).
//
// TWO SOURCES OF TRUTH, MERGED PER ROW. The store pages the unit's history
// (ClientApi::ListSessions: children_of per tree node, root_session_id or
// group_id for the flat listing), and the TUI's live set -- what the unit's
// streams and its status watch said last (TabActivity::unit_members) --
// overlays each row it knows: its state, failure and name. The live set
// moving refetches what is shown (Generation), so a row's state follows the
// watch without a poll.
//
// ORDER. Within a node, the live rows come first, waiting on the user before
// running before idle before finished-but-open, then the stored ones newest
// first: the live ones from one query (bounded: the server's run limits keep
// them few), the stored ones paged behind them.
//
// FOLDING. A node with something live under it is open by default; a
// finished one is closed (ListRow::open_by_default) -- the user's own fold
// wins either way, remembered per unit with the filters and the cursor.
//
// FILTERS ARE CONTROLS. Status checkboxes (needs you, running, failed, done)
// and a preset drop-down; the finder adds free text (title, preset, id). The
// tree with every box ticked and any preset is the tree; anything narrower
// lists the unit's matching members flat -- a tree filtered per node would
// hide a waiting run under a running parent the filter left out.

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <ftxui/dom/elements.hpp>

#include "minimal/client/sdk/host.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/task_worker.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/sdk/widgets.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::session_view {

namespace client = minimal::client;
namespace plugins = minimal::client::plugins;
namespace v1 = minimal::v1;

// --- ids -------------------------------------------------------------------

inline constexpr char kTreeViewId[] = "unit.tree";
inline constexpr char kFinderViewId[] = "unit.find";

inline constexpr char kStatusFilter[] = "status";
inline constexpr char kWaitingToggle[] = "waiting";
inline constexpr char kRunningToggle[] = "running";
inline constexpr char kFailedToggle[] = "failed";
inline constexpr char kDoneToggle[] = "done";
inline constexpr char kPresetFilter[] = "preset";
inline constexpr char kAnyPreset[] = "";   // the preset drop-down's first choice
inline constexpr char kTextFilter[] = "text";

// The views' own keys (ViewSpec::actions), beside the list.* ones.
inline constexpr char kWaitingAction[] = "unit.tree.waiting";
inline constexpr char kRunningAction[] = "unit.tree.running";
inline constexpr char kFailedAction[] = "unit.tree.failed";
inline constexpr char kDoneAction[] = "unit.tree.done";
inline constexpr char kPresetAction[] = "unit.tree.preset";
inline constexpr char kPopOutAction[] = "unit.tree.pop_out";
inline constexpr char kStopAction[] = "unit.tree.stop";
inline constexpr char kTerminateAction[] = "unit.tree.terminate";

// The filters: the tree's (status, preset) and the finder's (those and text).
std::vector<client::ListFilter> TreeFilters();
std::vector<client::ListFilter> FinderFilters();
// The keys each view declares.
std::vector<plugins::DeclaredAction> TreeActions();
std::vector<plugins::DeclaredAction> FinderActions();

// --- the unit, as the TUI knows it now -------------------------------------

struct UnitScope {
    std::string kind;       // "session", "group"; "" = the tab has no session
    std::string unit_id;    // the root session, or the group
    std::string title;      // the unit's name ("" until named)
    std::string shown;      // the member the tab's chat shows
    std::vector<plugins::UnitMember> members;   // the root first for a session unit
};

// The focused tab's unit (an empty scope when no tab is focused).
UnitScope FocusedScope(const plugins::TabActivitySnapshot& activity);

// The members with something live under them: the nodes shown open by
// default. A member is live unless it is done or gone.
std::set<std::string> OpenNodes(const UnitScope& scope);

// --- rows -------------------------------------------------------------------

// What a member is doing, by the row's merged word.
enum class MemberLive {
    kWaiting,   // on the user
    kRunning,
    kIdle,      // open, no turn running
    kDone,      // open, its task over
    kStored,    // not live
};

enum class MemberOutcome { kNone, kDone, kFailed, kCutOff };

// What the cost-tracker says a member spent -- its runs' included, the
// figure its `totals` gives. `usd` 0 is nothing to show (unknown, or none).
struct MemberCost {
    double usd = 0;
    bool partial = false;   // some of it unpriced: `usd` is a floor
};

struct MemberItem {
    enum class Kind { Member, Note };
    Kind kind = Kind::Member;
    std::string session_id;
    std::string title;          // never empty for a member: the name, the live title, the id's head
                                // (an unnamed root: "new session", as its tab says)
    std::string preset;
    MemberLive live = MemberLive::kStored;
    std::string prompt_kind;    // kWaiting: what it waits on, when known
    MemberOutcome outcome = MemberOutcome::kNone;
    bool run = false;           // a run its launcher's process started, not owned
    bool root = false;          // the unit's own session (the tree's top row)
    std::int64_t updated_at_unix_ms = 0;
    std::int64_t created_at_unix_ms = 0;   // orders live siblings: newest launched first
    MemberCost cost;            // fetched with the row's page (FetchCosts)
    std::string note;           // Note only
};

// A stored row as the list shows it, before the live overlay.
MemberItem ItemOf(const v1::SessionSummary& session);
// The live set's word on it, where it has one: its state ("unknown" says
// nothing), its failure, that it is a run another client started, and --
// when the store has no name -- its title.
void Overlay(MemberItem& item, const plugins::UnitMember& live);
// Which status checkbox a row answers to: kWaitingToggle, ...
const char* ToggleOf(const MemberItem& item);
// Waiting first, then running, idle, finished-but-open, stored.
int LiveRank(MemberLive live);
// Whether `item` passes the checkboxes and the (lowered) text.
bool Passes(const MemberItem& item, const client::ListFilterState& filter,
            const std::string& lowered_text);

// What the filters ask of the server: the live states the first page's live
// query takes (empty: none), and whether stored rows are paged, with which
// outcomes and presets.
struct QueryPlan {
    std::vector<v1::SessionLiveState> live;
    bool stored = false;
    std::vector<v1::SessionOutcome> outcomes;
    std::vector<std::string> presets;
};
QueryPlan PlanFor(const client::ListFilterState& filter);
// Every box ticked, any preset, no text: the tree; else the flat listing.
bool IsTree(const client::ListFilterState& filter);

// The cost column. The cost-tracker answers it, through the generic plugin
// channel: one `totals_many` call for a page's rows (several for a page past
// kTreeCostIdsPerCall), never one per row. Without the cost-tracker, or for
// a member it has nothing for, the column is empty.
inline constexpr char kCostPlugin[] = "cost-tracker";
inline constexpr char kCostMethod[] = "totals_many";
// A `totals_many` reply: each answered id's cost. A malformed reply answers
// nothing; an entry without a positive, finite `total_cost` is left out, and
// one that does not say `total_cost_known: true` is a floor.
std::map<std::string, MemberCost> ParseCosts(const std::string& reply);
// The cell: "$0.12", "<$0.01", "$123"; "+" after a floor; "" when there is
// nothing to show.
std::string CostCell(const MemberCost& cost);
// Sets each item's cost from the cost-tracker (blocking: a worker's): every
// call answered, or none set.
void FetchCosts(plugins::ClientApi& api, const std::vector<MemberItem*>& items);

// The stored rows' paging cursor, opaque to the list: "" = the first page.
std::string EncodeCursor(const v1::SessionCursor& cursor);
std::optional<v1::SessionCursor> DecodeCursor(const std::string& cursor);

// --- the source -------------------------------------------------------------

class MemberSource final : public client::ListDataSource {
public:
    enum class Mode {
        Tree,     // the panel: a tree while unfiltered, flat otherwise
        Finder,   // the finder: always flat
    };
    // `api` must not be null.
    MemberSource(plugins::ClientApi* api, Mode mode);

    std::optional<client::ListPage> Fetch(const client::ListPageRequest& request,
                                          std::string& error) override;
    std::uint64_t Generation() const override;

    // The unit now (UI thread). A change to its live set moves Generation;
    // another unit does not (the list's scope switch refetches it).
    void SetScope(UnitScope scope);
    UnitScope Scope() const;

private:
    std::optional<client::ListPage> Paged(const plugins::ClientApi::SessionQuery& base,
                                          const client::ListPageRequest& request,
                                          const UnitScope& scope, bool tree,
                                          std::string& error);
    static client::ListRow RowOf(MemberItem item, bool has_children,
                                 const std::set<std::string>& open);

    plugins::ClientApi* api_;
    Mode mode_;
    mutable std::mutex mtx_;
    UnitScope scope_;
    std::atomic<std::uint64_t> generation_{0};
};

// --- the shared state of the two views --------------------------------------

// The tree's model, the finder's (its own: a search never reshapes the tree)
// and what both read: the focused unit, the presets, the row look.
class UnitTree {
public:
    // `api`, `ui` must not be null; `actions` may be (Enter does nothing).
    UnitTree(plugins::ClientApi* api, plugins::HostUi* ui, plugins::HostActions* actions);
    ~UnitTree();
    UnitTree(const UnitTree&) = delete;
    UnitTree& operator=(const UnitTree&) = delete;

    const std::shared_ptr<client::ListModel>& tree() const { return tree_; }
    const std::shared_ptr<client::ListModel>& finder() const { return finder_; }

    // Follows the focused tab's unit (UI thread, before every render and
    // event): its live set into the sources, its remembered list state into
    // the models, and the presets once they arrive.
    void FollowFocus();
    const UnitScope& Scope() const { return scope_; }

    // What the kit draws with; `theme` and `keys` outlive the component.
    plugins::ListViewSpec TreeSpec(const client::Theme& theme, const plugins::ActionKeys* keys);
    plugins::ListViewSpec FinderSpec(const client::Theme& theme, const plugins::ActionKeys* keys);

    // Enter on a row: the member is shown in the tab.
    void Select(const client::ListRow& row) const;

    // "2 waiting · 3 running · 1 failed" of the unit's live set.
    std::string Counts() const;

    // One row: compact (the side column) or with its state and preset.
    ftxui::Element RenderRow(const client::ListRow& row, const client::Theme& theme,
                             bool compact) const;

    // The panel's line under the rows: a pending question or note, else the
    // counts. Set and cleared by the panel's keys.
    void SetNote(std::string note) { note_ = std::move(note); }
    const std::string& Note() const { return note_; }

private:
    void ApplyPresets();

    plugins::ClientApi* api_;
    plugins::HostUi* ui_;
    plugins::HostActions* actions_;
    std::shared_ptr<MemberSource> tree_source_;
    std::shared_ptr<MemberSource> finder_source_;
    std::shared_ptr<client::ListModel> tree_;
    std::shared_ptr<client::ListModel> finder_;
    UnitScope scope_;
    std::uint64_t seen_activity_ = 0;
    std::string note_;

    // The presets, fetched once on the worker; applied on the UI thread.
    struct Presets {
        std::mutex mtx;
        std::optional<std::vector<client::ListChoice>> landed;
        bool failed = false;   // asked and not answered: asked again on the next focus move
    };
    std::shared_ptr<Presets> presets_ = std::make_shared<Presets>();
    bool presets_asked_ = false;
    std::unique_ptr<plugins::TaskWorker> worker_;   // last: joined first
};

}  // namespace minimal::session_view
