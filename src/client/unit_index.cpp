#include "minimal/client/unit_index.hpp"

#include "minimal/client/sdk/utf8.hpp"

#include <algorithm>
#include <limits>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace minimal::client {

bool IsWaiting(const MemberRow& row) { return row.state == MemberState::kWaiting; }

bool NeedsAttention(const MemberRow& row) { return IsWaiting(row) || row.raised; }

bool IsBusy(const MemberRow& row) {
    return row.state == MemberState::kRunning || row.state == MemberState::kWaiting;
}

MemberState MemberStateOf(v1::SessionLiveState state) {
    switch (state) {
        case v1::SESSION_LIVE_STATE_NOT_LIVE: return MemberState::kGone;
        case v1::SESSION_LIVE_STATE_IDLE: return MemberState::kIdle;
        case v1::SESSION_LIVE_STATE_RUNNING: return MemberState::kRunning;
        case v1::SESSION_LIVE_STATE_WAITING: return MemberState::kWaiting;
        case v1::SESSION_LIVE_STATE_ENDED: return MemberState::kDone;
        default: return MemberState::kUnknown;
    }
}

namespace {

// How a task ended, as a failure: what a run that finished its job on its
// own, was paused or was cancelled never is. A session that ended with no
// task running (UNSPECIFIED) is not a failure either.
bool FailedStop(v1::StopReason reason, bool session_ended) {
    switch (reason) {
        case v1::STOP_REASON_END_TURN:
        case v1::STOP_REASON_STOP_SEQUENCE:
        case v1::STOP_REASON_PAUSED:
        case v1::STOP_REASON_CANCELLED:
            return false;
        case v1::STOP_REASON_UNSPECIFIED:
            return !session_ended;
        default:
            return true;
    }
}

}  // namespace

UnitIndex::UnitIndex(std::size_t capacity) : capacity_(std::max<std::size_t>(capacity, 1)) {}

void UnitIndex::EvictOne() {
    // A launcher goes only after what it launched: evicted first, its live
    // children were cut off from the unit's tree (Subtree, IsWithin), still
    // held and still counted.
    std::unordered_set<std::string_view> launchers;
    for (const auto& [id, row] : members_) {
        if (!row.launched_by.empty() && row.launched_by != id) launchers.insert(row.launched_by);
    }
    auto victim = members_.end();
    bool victim_leaf = false;
    bool victim_ended = false;
    for (auto it = members_.begin(); it != members_.end(); ++it) {
        const bool leaf = launchers.count(it->first) == 0;
        const bool ended = it->second.state == MemberState::kDone ||
                           it->second.state == MemberState::kGone;
        // A leaf before a launcher (a cycle has none: then any), an ended
        // member before a live one; among equals, the oldest.
        const auto rank = [](bool l, bool e) { return (l ? 2 : 0) + (e ? 1 : 0); };
        if (victim == members_.end() || rank(leaf, ended) > rank(victim_leaf, victim_ended) ||
            (rank(leaf, ended) == rank(victim_leaf, victim_ended) &&
             it->second.order < victim->second.order)) {
            victim = it;
            victim_leaf = leaf;
            victim_ended = ended;
        }
    }
    if (victim != members_.end()) members_.erase(victim);
}

MemberStatus& UnitIndex::Upsert(const std::string& session_id) {
    if (const auto it = members_.find(session_id); it != members_.end()) return it->second;
    if (members_.size() >= capacity_) EvictOne();
    MemberStatus& row = members_[session_id];
    row.session_id = session_id;
    row.order = next_order_++;
    return row;
}

bool UnitIndex::OnLaunched(const v1::SessionLaunchedEvent& evt) {
    if (evt.session_id().empty()) return false;
    if (const auto it = members_.find(evt.session_id());
        it != members_.end() && evt.generation() <= it->second.launch_generation) {
        return false;
    }
    // Its end may have come first, on a stream that joined after the start.
    std::vector<v1::SessionLaunchEndedEvent> ended;
    if (const auto it = early_ends_.find(evt.session_id()); it != early_ends_.end()) {
        ended = std::move(it->second);
        early_ends_.erase(it);
    }
    MemberStatus& row = Upsert(evt.session_id());
    row.launch_generation = evt.generation();
    row.launch_task_ended = false;
    row.launch_session_ended = false;
    row.session_gone = false;
    row.launched_by = evt.launched_by_session_id();
    row.root_session_id = evt.root_session_id();
    row.depth = evt.depth();
    if (!evt.title().empty() && row.title.empty()) row.title = evt.title();
    if (!evt.agent_preset().empty()) row.agent_preset = evt.agent_preset();
    // Announced (again): a task is starting -- a continue clears the last
    // one's failure.
    row.state = MemberState::kRunning;
    row.failed = false;
    row.heard = ++live_events_;
    // The event names no group: a session under a group's member is in the
    // member's group, which its launcher's row already says.
    if (row.group_id.empty()) {
        if (const auto* launcher = Find(row.launched_by)) row.group_id = launcher->group_id;
    }
    bool over = false;
    for (const auto& end : ended) {
        if (end.generation() >= evt.generation()) over = ApplyLaunchEnd(row, end) || over;
    }
    return !over;
}

bool UnitIndex::OnLaunchEnded(const v1::SessionLaunchEndedEvent& evt) {
    const auto it = members_.find(evt.session_id());
    if (it == members_.end()) {
        // Never announced here -- yet, or at all: kept for a start that may
        // still come on another stream, so that start arrives ended.
        if (evt.session_id().empty()) return false;
        if (early_ends_.size() >= capacity_ && early_ends_.count(evt.session_id()) == 0) {
            early_ends_.erase(early_ends_.begin());
        }
        // The newest launch's ends, each once: a task's and the session's.
        auto& ends = early_ends_[evt.session_id()];
        if (!ends.empty() && evt.generation() > ends.front().generation()) ends.clear();
        const bool known = std::any_of(ends.begin(), ends.end(), [&evt](const auto& end) {
            return end.generation() > evt.generation() ||
                   end.session_ended() == evt.session_ended();
        });
        if (!known) ends.push_back(evt);
        return false;
    }
    return ApplyLaunchEnd(it->second, evt);
}

bool UnitIndex::ApplyLaunchEnd(MemberStatus& row, const v1::SessionLaunchEndedEvent& evt) {
    if (evt.generation() < row.launch_generation) return false;   // an older launch's
    if (evt.generation() > row.launch_generation) {
        // A newer launch's end, outrunning its start: the start is old news.
        row.launch_generation = evt.generation();
        row.launch_task_ended = false;
        row.launch_session_ended = false;
    }
    if (evt.session_ended()) {
        if (row.launch_session_ended) return false;
        row.launch_session_ended = true;
        // Said with no task running (or ending with the session): a task's
        // end, heard or still to come, says how the launch went.
        if (!row.launch_task_ended) row.failed = FailedStop(evt.stop_reason(), true);
    } else {
        if (row.launch_task_ended) return false;
        row.launch_task_ended = true;
        row.failed = FailedStop(evt.stop_reason(), false);
    }
    row.state =
        row.launch_session_ended || row.session_gone ? MemberState::kGone : MemberState::kDone;
    row.heard = ++live_events_;
    return true;
}

void UnitIndex::OnEnded(const std::string& session_id) {
    const auto it = members_.find(session_id);
    if (it == members_.end()) return;
    it->second.state = MemberState::kGone;
    // The launch's session ended with it: a task end of the same launch
    // still in flight must not read it back as kDone -- nor one of a launch
    // generation the row never heard start.
    it->second.launch_session_ended = true;
    it->second.session_gone = true;
    it->second.heard = ++live_events_;
}

void UnitIndex::OnListed(const v1::SessionSummary& summary, std::uint64_t stamp) {
    if (summary.session_id().empty()) return;
    MemberStatus& row = Upsert(summary.session_id());
    row.launched_by = summary.launched_by_session_id();
    row.root_session_id = summary.root_session_id();
    row.depth = summary.depth();
    if (!summary.group_id().empty()) row.group_id = summary.group_id();
    row.created_at_unix_ms = summary.created_at_unix_ms();
    // What changes with time is the newest listing's to say: an older page
    // landing late would revert a rename and re-sort the siblings.
    // The watch's word (heard) outranks it too: a rename it carried came
    // after this listing was asked for.
    if (row.heard <= stamp && row.listed <= stamp) {
        if (!summary.name().empty()) row.title = summary.name();
        if (!summary.agent_preset().empty()) row.agent_preset = summary.agent_preset();
        row.updated_at_unix_ms = summary.updated_at_unix_ms();
    }
    // A listing is a page computed a while ago: what the launch events and
    // the watch said of a member since it was asked for outranks it, and so
    // does a listing asked for after it (rows a listing created were never
    // heard, and an older overlapping page overwrote the newer one's).
    if ((row.heard <= stamp && row.listed <= stamp) || row.state == MemberState::kUnknown) {
        row.listed = stamp;
        const MemberState state = MemberStateOf(summary.live_state());
        row.state = state != MemberState::kUnknown ? state
                    : summary.is_live()            ? MemberState::kIdle
                                                   : MemberState::kGone;
        // The stored outcome is the LAST turn's: a member working again has
        // not failed (yet).
        row.failed = !summary.outcome().failure().empty() && row.state != MemberState::kRunning &&
                     row.state != MemberState::kWaiting;
    }
    row.listed = std::max(row.listed, stamp);
    // Launched, yet the top of its own unit and in no group: its launcher's
    // process started it. (A group's members are such runs too -- and the
    // group's work.)
    row.run = summary.depth() == 0 && !summary.launched_by_session_id().empty() &&
              summary.group_id().empty();
}

void UnitIndex::OnWatchStatus(const v1::SessionStatus& status) {
    if (status.session_id().empty()) return;
    if (status.removed()) {
        members_.erase(status.session_id());
        return;
    }
    MemberStatus& row = Upsert(status.session_id());
    row.launched_by = status.launched_by_session_id();
    row.root_session_id = status.root_session_id();
    row.depth = status.depth();
    row.group_id = status.group_id();
    if (!status.name().empty()) row.title = status.name();
    if (!status.agent_preset().empty()) row.agent_preset = status.agent_preset();
    row.state = MemberStateOf(status.live_state());
    row.heard = ++live_events_;
    // The watch says nothing of outcomes: a failure stands until the member
    // works again.
    if (row.state == MemberState::kRunning || row.state == MemberState::kWaiting) {
        row.failed = false;
    }
}

void UnitIndex::OnWatchSnapshot(const std::string& scope_root, const std::string& scope_group,
                                const v1::SessionStatusSnapshot& snapshot) {
    std::unordered_set<std::string> present;
    for (const auto& member : snapshot.members()) {
        if (member.removed()) continue;
        present.insert(member.session_id());
    }
    // The scope as it stands: what it leaves out is not live -- ended a
    // while ago, or before this server started -- yet still a member, its
    // row stored (a removal comes as its own status). Except what a
    // truncated snapshot left out, which arrives when it next changes.
    if (!snapshot.truncated()) {
        for (auto& [id, row] : members_) {
            const bool in_scope =
                !scope_root.empty()
                    ? (row.session_id == scope_root || row.root_session_id == scope_root)
                    : (!scope_group.empty() && row.group_id == scope_group);
            // Heard now even when already gone: a listing asked for before
            // this snapshot must not bring it back.
            if (in_scope && present.count(id) == 0) {
                row.state = MemberState::kGone;
                row.heard = ++live_events_;
            }
        }
    }
    for (const auto& member : snapshot.members()) OnWatchStatus(member);
}

const MemberStatus* UnitIndex::Find(const std::string& session_id) const {
    if (session_id.empty()) return nullptr;
    const auto it = members_.find(session_id);
    return it == members_.end() ? nullptr : &it->second;
}

std::vector<const MemberStatus*> UnitIndex::Subtree(const std::string& root) const {
    std::unordered_map<std::string, std::vector<const MemberStatus*>> children;
    for (const auto& [id, row] : members_) {
        if (!row.launched_by.empty() && id != root) children[row.launched_by].push_back(&row);
    }
    for (auto& [launcher, kids] : children) {
        std::sort(kids.begin(), kids.end(),
                  [](const auto* a, const auto* b) { return a->order < b->order; });
    }
    std::vector<const MemberStatus*> out;
    // Depth-first; `seen` guards a launch-link cycle (no server makes one, but
    // a stale row must not hang the frame).
    std::unordered_set<std::string> seen{root};
    std::vector<const MemberStatus*> stack;
    const auto push_children = [&](const std::string& of) {
        const auto it = children.find(of);
        if (it == children.end()) return;
        for (auto kid = it->second.rbegin(); kid != it->second.rend(); ++kid) stack.push_back(*kid);
    };
    push_children(root);
    while (!stack.empty()) {
        const MemberStatus* row = stack.back();
        stack.pop_back();
        if (!seen.insert(row->session_id).second) continue;
        out.push_back(row);
        push_children(row->session_id);
    }
    return out;
}

std::vector<const MemberStatus*> UnitIndex::GroupMembers(const std::string& group_id) const {
    std::vector<const MemberStatus*> out;
    if (group_id.empty()) return out;
    for (const auto& [id, row] : members_) {
        if (row.group_id == group_id && row.depth == 0) out.push_back(&row);
    }
    std::sort(out.begin(), out.end(),
              [](const auto* a, const auto* b) { return a->order < b->order; });
    return out;
}

bool UnitIndex::IsWithin(const std::string& session_id, const std::string& ancestor) const {
    if (session_id.empty() || ancestor.empty()) return false;
    std::string at = session_id;
    // Bounded by the index: a chain longer than it has a cycle in it.
    for (std::size_t hops = 0; hops <= members_.size(); ++hops) {
        if (at == ancestor) return true;
        const MemberStatus* row = Find(at);
        if (row == nullptr || row->launched_by.empty()) return false;
        at = row->launched_by;
    }
    return false;
}

std::string UnitIndex::GroupOf(const std::string& session_id) const {
    std::string at = session_id;
    for (std::size_t hops = 0; hops <= members_.size(); ++hops) {
        const MemberStatus* row = Find(at);
        if (row == nullptr) return {};
        if (!row->group_id.empty()) return row->group_id;
        if (row->launched_by.empty()) return {};
        at = row->launched_by;
    }
    return {};
}

// --- Navigation ----------------------------------------------------------------

namespace {

const MemberRow* RowOf(const std::vector<MemberRow>& rows, const std::string& id) {
    for (const auto& row : rows) {
        if (row.session_id == id) return &row;
    }
    return nullptr;
}

// The row's launcher WITHIN the unit: "" for the root or a group's member --
// a launcher outside the rows (a popped-out member's) is no level to go up to.
// A row naming itself as its launcher has none: it is no child of itself.
std::string ParentInUnit(const std::vector<MemberRow>& rows, const MemberRow& row) {
    if (row.launched_by.empty() || row.launched_by == row.session_id ||
        RowOf(rows, row.launched_by) == nullptr) {
        return {};
    }
    return row.launched_by;
}

// Where the tree ranks a row among its siblings (session-view's unit tree:
// waiting on the user, then running, idle, finished but open, stored).
int TreeRank(const MemberRow& row) {
    switch (row.state) {
        case MemberState::kWaiting: return 0;
        case MemberState::kUnknown:   // announced, nothing heard yet: just launched
        case MemberState::kRunning: return 1;
        case MemberState::kIdle: return 2;
        case MemberState::kDone: return 3;
        case MemberState::kGone: return 4;
    }
    return 4;
}

// `parent`'s children within the unit as the tree lists them: by rank;
// within one, the live newest launched first and the stored by last
// activity, newest first (session-view's sort, and its listing's order for
// stored rows), the id breaking a tie. A row no listing has named yet was
// just launched: newest, among its kind in reverse launch order (the rows
// are in launch order -- stepping in it moved "previous" DOWN the tree).
std::vector<const MemberRow*> ChildrenInTreeOrder(const std::vector<MemberRow>& rows,
                                                  const std::string& parent) {
    struct Keyed {
        const MemberRow* row;
        int rank;
        std::int64_t when;          // INT64_MAX when not listed yet
        std::size_t unheard_order;  // reverse launch order, for the unlisted
    };
    std::vector<Keyed> children;
    for (std::size_t i = rows.size(); i-- > 0;) {
        const MemberRow& row = rows[i];
        if (ParentInUnit(rows, row) != parent) continue;
        const int rank = TreeRank(row);
        const std::int64_t stamp =
            row.state == MemberState::kGone ? row.updated_at_unix_ms : row.created_at_unix_ms;
        children.push_back({&row, rank,
                            stamp > 0 ? stamp : std::numeric_limits<std::int64_t>::max(),
                            children.size()});
    }
    std::sort(children.begin(), children.end(), [](const Keyed& a, const Keyed& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.when != b.when) return a.when > b.when;
        if (a.when != std::numeric_limits<std::int64_t>::max()) {
            return a.row->session_id < b.row->session_id;
        }
        return a.unheard_order < b.unheard_order;
    });
    std::vector<const MemberRow*> ordered;
    ordered.reserve(children.size());
    for (const auto& child : children) ordered.push_back(child.row);
    return ordered;
}

}  // namespace

std::string MemberMoveTarget(const std::vector<MemberRow>& rows, const std::string& selected,
                             MemberMove move) {
    const MemberRow* at = RowOf(rows, selected);
    if (at == nullptr) return {};
    switch (move) {
        case MemberMove::kLauncher:
            return ParentInUnit(rows, *at);
        case MemberMove::kFirstChild: {
            // The top one in the tree, where the eye goes from its launcher.
            const auto children = ChildrenInTreeOrder(rows, selected);
            return children.empty() ? std::string() : children.front()->session_id;
        }
        case MemberMove::kRoot: {
            // Up the launch links to the top that is in the unit; the unit's
            // root for a session unit, the member above it in a group.
            const MemberRow* top = at;
            for (std::size_t hops = 0; hops < rows.size(); ++hops) {
                const std::string parent = ParentInUnit(rows, *top);
                if (parent.empty()) break;
                top = RowOf(rows, parent);
            }
            return top->session_id == selected ? std::string() : top->session_id;
        }
        case MemberMove::kNextSibling:
        case MemberMove::kPreviousSibling: {
            const auto siblings = ChildrenInTreeOrder(rows, ParentInUnit(rows, *at));
            if (siblings.size() < 2) return {};
            std::size_t index = 0;
            while (index < siblings.size() && siblings[index] != at) ++index;
            const std::size_t n = siblings.size();
            const std::size_t next = move == MemberMove::kNextSibling ? (index + 1) % n
                                                                      : (index + n - 1) % n;
            return siblings[next]->session_id;
        }
    }
    return {};
}

namespace {

// A title as one line: a launch's title is its task, and a task may run to
// paragraphs -- a crumb is a label, so its first line, without the blanks
// around it.
// A title is the server's word -- a model wrote a launch's -- so a control
// character in it never reaches a label (and the terminal) raw.
std::string LabelLine(const std::string& title) {
    std::string_view line(title);
    line = line.substr(0, line.find('\n'));
    const auto first = line.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    const auto last = line.find_last_not_of(" \t\r");
    return StripControlChars(line.substr(first, last - first + 1));
}

}  // namespace

plugins::MemberPath MemberPathOf(const std::vector<MemberRow>& rows,
                                 const std::string& session_id) {
    plugins::MemberPath path;
    const auto find = [&rows](const std::string& id) -> const MemberRow* {
        if (id.empty()) return nullptr;
        for (const auto& row : rows) {
            if (row.session_id == id) return &row;
        }
        return nullptr;
    };
    // A launch chain never revisits a member; a malformed one (a cycle the
    // index was told of) ends at the first member seen twice.
    std::unordered_set<std::string> seen;
    for (const MemberRow* row = find(session_id);
         row != nullptr && seen.insert(row->session_id).second; row = find(row->launched_by)) {
        path.push_back({row->session_id, LabelLine(row->title)});
    }
    std::reverse(path.begin(), path.end());
    return path;
}

bool ShouldFollow(bool follow_enabled, bool viewing_launcher, bool editor_empty) {
    return follow_enabled && viewing_launcher && editor_empty;
}

}  // namespace minimal::client
