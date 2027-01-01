#pragma once

// Retention: turning expired sessions into run records, automatically.
//
// A stored session carries a retention CLASS (session_database.hpp); the
// class's duration lives in settings (config/retention.hpp) and is looked up
// here, at sweep time. A session expires once it has been idle -- no
// activity, not live -- for its class's duration ("0": as soon as it ends).
// Each on its own: a child session has its own class (its root's when it
// started) and its own clock, and purging one says nothing about another. Expiry PURGES: the transcript, its compactions and its
// tool-output spills go; the row stays as the run record (name, preset,
// links, outcome), so cost history and "what did that run do" survive.
//
// Groups expire as a unit: no member is purged while its group is still
// running (a review's merger resumes the planner long after the planner's own
// run ended), and a finished group's members go together once every one of
// them has expired. A group left running past kAbandonedGroupIdle with
// nothing live is closed as `done` first.
//
// The sweeper runs on its own thread: at server start (required -- the server
// exits soon after its last client, so a periodic tick alone would rarely
// fire), whenever a session leaves the registry, and every
// kRetentionSweepInterval. Each of the thread's passes is a pending task
// (core.pending_tasks) while it runs, so the server does not exit in the
// middle of one; the idle thread between passes holds nothing. `minimal
// sessions prune` runs the same pass on demand through Run(), with overrides
// -- inside its RPC, which holds the server as any call in flight does.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "minimal/common/logger.hpp"
#include "minimal/config/retention.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
#include "minimal/session/session_database.hpp"

namespace minimal::agent {

// One pass's selection. Defaults are the automatic pass: each session's own
// class decides.
struct PruneRequest {
    bool dry_run = false;
    // Expire anything idle at least this long, whatever its class says
    // (keep included only when `classes` names it).
    std::optional<std::int64_t> older_than_seconds;
    // Only sessions in these classes; empty = any but keep.
    std::vector<std::string> classes;
    std::vector<std::string> agent_presets;     // empty = any
    std::optional<std::string> project_root;    // nullopt = every project
    // Delete run records (already-purged rows) instead of purging.
    bool records = false;
    // A manual prune's page (PruneSessions): at most this many units -- a
    // root alone, or a group's members together -- purged or skipped, in
    // unit order after `after`; in records mode, this many rows scanned
    // after it. The report's `next` is where the next page starts. 0: the
    // automatic pass's rule (stop after kPurgeSessionsPerPass purged; in
    // records mode, a page of kPurgeSessionsPerPass rows).
    std::size_t page_size = 0;
    // A PruneReport::next of the same request; "" starts at the beginning.
    // Records mode refuses one it did not write (std::invalid_argument).
    std::string after;
};

struct PruneReport {
    std::vector<std::string> purged;        // roots purged (or that would be, dry run)
    std::vector<std::string> deleted;       // run records deleted (records mode)
    std::vector<std::string> skipped_live;  // expired, but something in it is live
    std::vector<std::string> closed_groups; // abandoned groups closed as done (first page)
    std::string next;                       // "" = nothing left past this page
};

class RetentionSweeper {
public:
    // The registry's half: liveness and reservations. try_reserve claims
    // every id or none (false when any is live or already claimed); a claimed
    // id refuses resume ("being pruned") until release.
    struct Registry {
        std::function<bool(const std::string& session_id)> is_live;
        std::function<bool(const std::vector<std::string>& ids)> try_reserve;
        std::function<void(const std::vector<std::string>& ids)> release;
        // Optional: these sessions were purged or deleted -- nothing can
        // reopen them (the registry tells the plugins: SessionObserver::
        // OnSessionDeleted).
        std::function<void(const std::vector<std::string>& ids)> removed;
    };

    // `tasks` (optional): where each pass registers as pending.
    RetentionSweeper(session::SessionDatabase& db, config::RetentionSettings retention,
                     Registry registry, common::Logger& logger,
                     std::chrono::milliseconds interval,
                     lifetime::PendingTaskService* tasks = nullptr);
    ~RetentionSweeper();

    RetentionSweeper(const RetentionSweeper&) = delete;
    RetentionSweeper& operator=(const RetentionSweeper&) = delete;

    // Starts the thread; its first pass runs at once (the startup sweep). A
    // no-op once stopped.
    void Start();
    // Requests a pass soon (a session left the registry). Never blocks.
    void Wake();
    // Joins the thread; a batch in progress finishes first. Idempotent.
    void Stop();

    // One pass, synchronously, serialized with the thread's own.
    PruneReport Run(const PruneRequest& request);

    const config::RetentionSettings& retention() const { return retention_; }

    // Passes the thread has finished (the startup sweep is the first). At
    // least 1 means the startup pass is over; a wake that arrived during a
    // pass still starts another one right after, so "settled" holds only
    // while nothing wakes the sweeper (no session leaves, no tick is due).
    std::uint64_t passes_completed() const { return passes_.load(std::memory_order_acquire); }

    // When `row` expires under its class, as a Unix ms timestamp; nullopt for
    // keep, an unknown class and a row with no class.
    static std::optional<std::int64_t> ExpiresAt(const config::RetentionSettings& retention,
                                                 const std::optional<std::string>& retention_class,
                                                 std::int64_t updated_at_unix_ms);

private:
    void ThreadMain();
    // Finishes purges a crash cut short (marked, transcript not yet gone), in
    // `project_root` (nullopt: every project).
    void FinishUnfinishedPurges(const std::optional<std::string>& project_root);
    // Groups left running with nothing live, in `project_root` (nullopt:
    // every project), closed as done.
    std::vector<std::string> CloseAbandonedGroups(const std::optional<std::string>& project_root,
                                                  bool dry_run);
    // One unit -- a session, or a group's every member -- purged together:
    // reserve it, mark, remove spills, delete transcripts, release. kLive
    // when something in it is (or went) live; kGone when it was deleted
    // meanwhile and there was nothing to purge.
    enum class PurgeOutcome { kPurged, kLive, kGone };
    // `purged`: the ids it marked (kPurged only).
    PurgeOutcome PurgeUnit(const std::vector<std::string>& ids, std::vector<std::string>& purged);

    session::SessionDatabase& db_;
    const config::RetentionSettings retention_;
    Registry registry_;
    common::Logger& logger_;
    const std::chrono::milliseconds interval_;
    lifetime::PendingTaskService* const tasks_;

    std::mutex run_mu_;  // one pass at a time, thread or on-demand

    std::mutex mu_;
    std::condition_variable cv_;
    bool wake_ = false;
    bool stopping_ = false;
    std::thread thread_;
    std::mutex join_mu_;  // one Stop() joins; a concurrent one waits for it
    std::atomic<std::uint64_t> passes_{0};
};

}  // namespace minimal::agent
