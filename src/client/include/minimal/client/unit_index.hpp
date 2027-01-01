#pragma once

// Units of work, client side (ARCHITECTURE.md "TUI layout"). A tab shows ONE
// unit -- a root session and the sessions under it, or a run group and its
// members (each with the sessions under it) -- and its chat shows one MEMBER
// of it at a time.
//
// UnitIndex is what the client knows of members it may not be attached to:
// fed by the SessionLaunchedEvent / SessionLaunchEndedEvent a unit's streams
// carry (a launch is announced on every owning ancestor's stream, so the
// root's stream alone hears the whole tree), by the WatchSessions status
// stream (what an unattached member is doing, and that it waits on the
// user), and by listings (a unit opened from the store). Bounded
// (kUnitIndexCapacity): the LIVE set is small by the server's run limits;
// history is ListSessions' to page.
//
// Pure: no gRPC, no threads, no clock. AppState holds one under its lock.
// The navigation rules below are pure over MemberRow, so they are testable
// without a server.

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "minimal/client/sdk/member_path.hpp"
#include "minimal/client/unit_policy.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client {

enum class UnitKind {
    kSession,   // a root session and the sessions under it
    kGroup,     // a run group's members and the sessions under each
};

// What a member is doing, as far as the client knows.
enum class MemberState {
    kUnknown,   // announced, nothing heard since (no watch, not attached)
    kIdle,
    kRunning,
    kWaiting,   // parked on a question a client must answer
    kDone,      // its task over; the session is still open
    kGone,      // not live in the server any more: its transcript is stored
};

struct MemberStatus {
    std::string session_id;
    std::string launched_by;       // "" for a session that tops its own unit
    std::string root_session_id;   // its unit's top; "" when it is the top
    std::string group_id;          // its run group's (a member's, for one under it)
    int depth = 0;
    std::string title;             // its name, else the launch's title
    std::string agent_preset;
    MemberState state = MemberState::kUnknown;
    bool failed = false;           // its last task ended in a failure
    // A run its launcher's process started (a `minimal run` from bash), not
    // owned: in the tree, never counted as the unit's work.
    bool run = false;
    std::uint64_t order = 0;       // when first heard of: siblings in launch order
    // The store's, from a listing (0 until one names it): the unit tree
    // orders siblings by these, and the member steps follow it.
    std::int64_t created_at_unix_ms = 0;
    std::int64_t updated_at_unix_ms = 0;
    // When a live source (a launch event, the watch) last said what it is
    // doing: a listing computed before that is older news (OnListed).
    std::uint64_t heard = 0;
    // The stamp of the newest listing applied to it: an older listing that
    // lands after it is older news too.
    std::uint64_t listed = 0;
    // The newest launch heard of it (SessionLaunchedEvent.generation), and
    // which of that launch's ends were heard: its task's, the session's. A
    // launch is announced on several streams of ours, which interleave as
    // they will: its start may come again after its end, and the session's
    // end before its task's.
    std::uint64_t launch_generation = 0;
    bool launch_task_ended = false;
    bool launch_session_ended = false;
    // The session itself ended (OnEnded), apart from any launch: a launch
    // end with a generation this row never saw started must not read it
    // back as kDone. Only a launch's start says it runs again.
    bool session_gone = false;
};

// One member of a unit, in the unit's tree order, as a tab shows it.
struct MemberRow {
    std::string session_id;
    std::string launched_by;   // "" for the unit's root (or a group's member)
    int level = 0;             // 0: the root / a group's member; 1: its children; ...
    std::string title;         // "" until named
    MemberState state = MemberState::kUnknown;
    bool failed = false;
    bool run = false;          // not owned (MemberStatus::run)
    std::int64_t created_at_unix_ms = 0;   // MemberStatus's; 0 = not listed yet
    std::int64_t updated_at_unix_ms = 0;
    bool attached = false;     // this client holds its stream
    bool raised = false;       // a plugin raised attention on it (AttentionSink)
};

bool IsWaiting(const MemberRow& row);
// Waiting on the user, or raised by a plugin: what jump.attention lands on.
bool NeedsAttention(const MemberRow& row);
// Running or waiting: work that closing its tab would leave (or stop).
bool IsBusy(const MemberRow& row);

class UnitIndex {
public:
    explicit UnitIndex(std::size_t capacity = kUnitIndexCapacity);

    // An owned run announced on one of this client's streams; a continue is
    // a new launch. Ordered by the launch's generation: an older launch, or
    // one heard again (another stream of ours, maybe after its end), is old
    // news, and so is an end of an older launch or one already heard. For
    // one launch the session's end makes it gone and its task's end says
    // whether it failed, whichever came first. An end heard before any start
    // (a stream that joined late, its start still on another) is kept until
    // the start: the member then arrives ended. True when the event was news
    // to a member that runs or ran (the row changed by it).
    bool OnLaunched(const v1::SessionLaunchedEvent& evt);
    bool OnLaunchEnded(const v1::SessionLaunchEndedEvent& evt);
    // This client ended it (EndSession TERMINATE): gone, ahead of the watch.
    void OnEnded(const std::string& session_id);
    // A stored row (a unit or group opened from a listing). `stamp`: Stamp()
    // taken before the listing was asked for -- what a launch event or the
    // watch said of the member since outranks the row's state, failure,
    // title, preset and updated_at (its links are taken either way), and so
    // does a newer listing already applied.
    void OnListed(const v1::SessionSummary& row, std::uint64_t stamp);
    // The live sources' clock: what a listing asked for now is to be
    // compared against.
    std::uint64_t Stamp() const { return live_events_; }
    // The watch: one member whole (it replaces the row; `removed` drops it),
    // or the scope as it stands (`scope_root`: a unit's top; else
    // `scope_group`) -- a member of that scope it leaves out is not live any
    // more and is marked gone, never dropped: an ended member stays a member.
    // A truncated snapshot leaves out what it has no room for: those rows
    // stand as they were.
    void OnWatchStatus(const v1::SessionStatus& status);
    void OnWatchSnapshot(const std::string& scope_root, const std::string& scope_group,
                         const v1::SessionStatusSnapshot& snapshot);

    const MemberStatus* Find(const std::string& session_id) const;
    // The sessions under `root`, depth-first, each level in launch order.
    // `root` itself is not included.
    std::vector<const MemberStatus*> Subtree(const std::string& root) const;
    // A run group's members (the tops of their own units), in launch order.
    std::vector<const MemberStatus*> GroupMembers(const std::string& group_id) const;
    // Whether `ancestor` is `session_id` or above it by launch links.
    bool IsWithin(const std::string& session_id, const std::string& ancestor) const;
    // The group `session_id` belongs to, through its launchers ("" none).
    std::string GroupOf(const std::string& session_id) const;

    std::size_t size() const { return members_.size(); }
    std::size_t capacity() const { return capacity_; }

private:
    // The row for `session_id`, made when new -- evicting first when full
    // (EvictOne): a leaf before a launcher, then an ended member before a
    // live one, the oldest among equals.
    MemberStatus& Upsert(const std::string& session_id);
    void EvictOne();
    // Applies `evt` to the row: false when it was old news.
    bool ApplyLaunchEnd(MemberStatus& row, const v1::SessionLaunchEndedEvent& evt);

    std::size_t capacity_;
    std::uint64_t next_order_ = 0;
    std::uint64_t live_events_ = 0;
    std::unordered_map<std::string, MemberStatus> members_;
    // Ends heard of sessions no row holds yet, until their start arrives;
    // bounded by the index's capacity (any one goes when it is full).
    std::unordered_map<std::string, std::vector<v1::SessionLaunchEndedEvent>> early_ends_;
};

MemberState MemberStateOf(v1::SessionLiveState state);

// --- Navigation (pure over a unit's rows) -------------------------------------

enum class MemberMove {
    kLauncher,          // up one level: the session that launched it
    kFirstChild,        // down one level: the first of its children
    kRoot,              // the unit's root (a group: the member it is under)
    kNextSibling,       // the next of its launcher's children (wraps)
    kPreviousSibling,
    // Children in the members tree's order: waiting on the user, running,
    // idle, finished, stored; newest first within each.
};

// The member `move` lands on from `selected`, "" when there is none (the root
// has no launcher, a leaf no child, an only child no sibling). Siblings of a
// group's members are the group's other members.
std::string MemberMoveTarget(const std::vector<MemberRow>& rows, const std::string& selected,
                             MemberMove move);

// Where `session_id` sits among a unit's rows: the unit's root first (the
// top of the launch chain within the rows), `session_id` last; empty when it
// is not one of them. Each title is its first line (a launch's title is its
// task); one not known yet is "".
plugins::MemberPath MemberPathOf(const std::vector<MemberRow>& rows,
                                 const std::string& session_id);

// The follow rule (tree.follow): a blocking child is shown only when the user
// is looking at its launcher -- the focused tab shows it -- and has nothing
// typed; anywhere else it would take the chat from under them.
bool ShouldFollow(bool follow_enabled, bool viewing_launcher, bool editor_empty);

}  // namespace minimal::client
