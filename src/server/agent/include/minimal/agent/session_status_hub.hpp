#pragma once

// The registry's STATUS HUB: what WatchSessions streams from. Sessions tell it
// when their status may have moved -- a turn starting or ending, a prompt
// opening or resolved, a pause, a metadata change, the session ending -- and
// each watcher, filtered to one scope (a unit or a run group), takes the
// members that moved. See ARCHITECTURE.md "The status watch".
//
// THE HUB ROUTES CHANGES, IT DOES NOT HOLD STATUS. A transition only marks the
// member changed for every watcher whose scope holds it; the watcher's own
// thread then reads the member's status where ListSessions reads it (the
// registry and the session), so a watch and a listing can never disagree, and
// a burst of transitions costs one read. What the hub keeps per member is
// where it sits (what a scope selects on) and, once it left the registry, when
// and under what labels -- the one thing nothing else still holds.
//
// NEVER BLOCKS A SESSION. A publisher takes the hub's lock for a lookup and a
// queue push, nothing more: the lock is a leaf (nothing is called out under
// it), so a session may notify under its own locks. A watcher that stops
// taking is bounded, not waited for: each member is queued once however often
// it changes, and past Limits::queue the watcher's queue is dropped whole and
// it is resynced -- its next batch says so and carries a fresh snapshot.
//
// ORDER: a watch's first batch is its snapshot, read under the lock when the
// batch is taken; until then nothing is queued for it (the snapshot will hold
// it), and from then on every change is. So no change falls between the
// snapshot and the changes after it, and none is sent twice. Changes come
// out oldest first per watcher.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "minimal/agent/policy.hpp"

namespace minimal::agent {

// What a session's status is labelled with (Session::StatusLabels).
struct SessionLabels {
    std::string name;
    std::string agent_preset;       // the preset KEY
    std::string agent_preset_name;  // its display name (frontmatter `name:`)
    std::string model;              // "<provider>/<model>"
};

// One session as the hub knows it.
struct StatusMember {
    std::string session_id;
    std::string launched_by_session_id;
    // The unit it runs in, and how deep (SessionInfo's); "" and 0 for a
    // session that tops its own unit.
    std::string root_session_id;
    int depth = 0;
    // Its run group: its own, or -- for a session under a member -- its
    // unit top's (Joined, Regrouped).
    std::string group_id;
    std::string project_root;
    // When it opened in this server (wall clock, ms).
    std::int64_t opened_at_unix_ms = 0;
    // Set once it left the registry (terminated, reaped, closed for a
    // resume): when, and what it was last labelled.
    struct Ended {
        std::int64_t at_unix_ms = 0;
        SessionLabels labels;
    };
    std::optional<Ended> ended;
};

// What one watch selects.
struct StatusScope {
    enum class Kind {
        // A unit: the session `id` and every session under it
        // (root_session_id == id), at any depth.
        kUnit,
        // A run group: its members, in any project, and every session under
        // each of them.
        kGroup,
    };
    Kind kind = Kind::kUnit;
    std::string id;
};

// The hub's bounds (agent/policy.hpp); a test shrinks them to reach the
// edges. At namespace scope so Make can default it.
struct StatusHubLimits {
    std::size_t queue = kStatusWatchQueueMax;
    std::size_t snapshot = kStatusWatchSnapshotMax;
    std::size_t ended = kStatusEndedMax;
    std::chrono::milliseconds ended_retention = kStatusEndedRetention;
};

class SessionStatusHub : public std::enable_shared_from_this<SessionStatusHub> {
public:
    using Limits = StatusHubLimits;

    // What a watcher takes at once.
    struct Batch {
        // The watcher fell behind (its queue overflowed): what it was told
        // before is stale. Always comes with a snapshot.
        bool resync = false;
        // `members` is the whole scope as it stands -- the first batch of
        // every watch, and every one after a resync -- instead of the members
        // that changed.
        bool snapshot = false;
        // A snapshot that left members out past Limits::snapshot (live ones
        // are kept first, then the most recently ended).
        bool truncated = false;
        // A snapshot's members; otherwise the members that changed, in the
        // order they first changed since the last batch.
        std::vector<StatusMember> members;
        // Never in a snapshot: members forgotten since the last batch.
        std::vector<std::string> removed;
    };

    class Watch;

    // Always owned by a shared_ptr (the registry's): an open watch holds it
    // too, and may outlive the registry's own hold; a session's notifier
    // holds it weakly.
    static std::shared_ptr<SessionStatusHub> Make(Limits limits = {});

    SessionStatusHub(const SessionStatusHub&) = delete;
    SessionStatusHub& operator=(const SessionStatusHub&) = delete;

    // --- the registry's lifecycle calls. Any thread; never block. ---------
    // A session became findable (a resume rejoins: its ended record goes).
    void Joined(StatusMember member);
    // It left the registry: kept, ended, until Limits::ended_retention or
    // Limits::ended push it out (checked as members leave and snapshots are
    // taken). Pushed out is not removed: its stored row is still there, so
    // watchers are not told -- a later snapshot just leaves it out.
    void Left(const std::string& session_id, SessionLabels labels);
    // Nothing can reopen them any more (deleted, or purged to a run record):
    // watchers are told (Batch::removed), and the hub forgets them.
    void Forgotten(const std::vector<std::string>& session_ids);
    // Live sessions joined a group (UpdateGroup): the group's watchers gain
    // them, and every session under each.
    void Regrouped(const std::vector<std::string>& session_ids, const std::string& group_id);

    // A transition: the session's status may have moved. Unknown ids (a
    // session not yet published, or long forgotten) are ignored.
    void Changed(const std::string& session_id);
    // Changed(session_id), as a function a session and its transport carry.
    // Holds the hub weakly: a transport outliving it (a detached thread's
    // late publish) notifies nobody.
    std::function<void()> NotifierFor(const std::string& session_id);

    // Opens a watch on `scope`. Its first batch is the scope's snapshot.
    std::unique_ptr<Watch> Open(StatusScope scope);

    std::size_t watcher_count() const;
    std::size_t member_count() const;

private:
    struct Watcher;
    struct Record {
        StatusMember member;
        std::chrono::steady_clock::time_point ended_since{};
    };

    explicit SessionStatusHub(Limits limits) : limits_(limits) {}

    // mutex_ held, for all of these.
    bool InScopeLocked(const StatusScope& scope, const StatusMember& member) const;
    void MarkLocked(const StatusMember& member);
    // Queues one member for one watcher -- as changed, or (`removed`) as
    // forgotten -- or resyncs the watcher when its queue is full.
    void EnqueueLocked(Watcher& watcher, const std::string& session_id, bool removed) const;
    bool QueuedLocked(const std::string& session_id) const;
    void PruneEndedLocked();
    Batch TakeLocked(Watcher& watcher);
    void Close(const std::shared_ptr<Watcher>& watcher);

    const Limits limits_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Record> members_;
    std::size_t ended_count_ = 0;
    std::vector<std::shared_ptr<Watcher>> watchers_;
};

// One open watch: the hub's half of a WatchSessions stream. Taken from by one
// thread (the stream's); destroying it leaves the hub.
class SessionStatusHub::Watch {
public:
    ~Watch();
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;

    // Waits up to `wait` for a batch: the snapshot first, then whatever
    // changed since the last one (a resync batch when the queue overflowed
    // meanwhile). nullopt when nothing came.
    std::optional<Batch> Next(std::chrono::milliseconds wait);

private:
    friend class SessionStatusHub;
    Watch(std::shared_ptr<SessionStatusHub> hub, std::shared_ptr<Watcher> watcher)
        : hub_(std::move(hub)), watcher_(std::move(watcher)) {}

    std::shared_ptr<SessionStatusHub> hub_;
    std::shared_ptr<Watcher> watcher_;
};

}  // namespace minimal::agent
