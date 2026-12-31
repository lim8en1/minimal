#pragma once

// The scheduler: the schedules, the timer that fires them, and the hold that
// keeps the server up while any is pending.
//
// KEEP-ALIVE. While at least one schedule exists the scheduler holds one
// core.pending_tasks task (lifetime/pending_task_service.hpp) -- the same
// hold a starting server's "awaiting first client" is -- so the idle exit
// waits for the schedule as it waits for a client. The hold is released only
// after the last schedule's prompt is delivered: by then the session holds
// the server itself (a staged prompt keeps it from settling), until its turn
// is done. With no schedule left the server exits by the normal idle rules.
//
// FIRING. A due schedule is handed to its FireTarget outside the lock (a
// reopen builds a session); a one-time schedule is removed once delivered, a
// recurring one moves to its next run after NOW, so runs it missed are not
// replayed one by one (the catch-up rule: a late run fires once, saying so,
// and the schedule continues from now). A schedule whose session is gone is
// dropped; one the server could not take yet is retried, a bounded number
// of times. Once the server is shutting down nothing fires: what comes due
// then fires late at the next start.
//
// Thread-safe. The timer thread is Start()ed by the plugin; tests drive
// RunDue() themselves on a clock of their own.

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "minimal/common/logger.hpp"
#include "minimal/lifetime/pending_task_service.hpp"
#include "schedule.hpp"
#include "schedule_store.hpp"

namespace minimal::scheduler {

// Wall-clock time, injectable: every due time and every "now" comes from it.
class Clock {
public:
    virtual ~Clock() = default;
    virtual std::int64_t NowMillis() const = 0;  // Unix-epoch milliseconds
};

class SystemClock final : public Clock {
public:
    std::int64_t NowMillis() const override;
};

// What became of one fire.
enum class FireOutcome {
    kDelivered,  // staged in the session, which now holds the server
    kGone,       // the session no longer exists: drop its schedules
    kRetry,      // the server could not take it yet: try again shortly
    kLost,       // it cannot be delivered (logged): the run is skipped
};

struct FireResult {
    FireOutcome outcome = FireOutcome::kLost;
    std::string detail;  // why, for the log
};

// Where a due prompt goes: its session, reopened from the store if the
// reaper closed it. `meta` are the frame's attributes (schedule, due, cron).
class FireTarget {
public:
    virtual ~FireTarget() = default;
    virtual FireResult Fire(const std::string& session_id, const std::string& content,
                            const std::map<std::string, std::string>& meta) = 0;
};

class Scheduler {
public:
    struct Deps {
        ScheduleStore& store;
        FireTarget& target;
        const Clock& clock;
        lifetime::PendingTaskService* pending = nullptr;  // null: holds nothing
        common::Logger& logger;
    };
    // Loads the stored schedules, and holds the server when there are any.
    explicit Scheduler(Deps deps);
    ~Scheduler();

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // The timer thread; Stop joins it. Idempotent both ways.
    void Start();
    void Stop();

    // The new schedule, or `error` (for the model or the person) when it is
    // refused: a bound reached, a time not in the future or too far, a cron
    // expression that does not parse, a prompt empty or too long, a store
    // that could not keep it.
    struct Added {
        std::optional<Schedule> schedule;
        std::string error;
    };
    Added AddOnce(const std::string& session_id, std::int64_t due_ms, const std::string& prompt);
    Added AddRecurring(const std::string& session_id, const std::string& cron,
                       const std::string& prompt);

    // By next run, soonest first.
    std::vector<Schedule> List() const;
    std::vector<Schedule> ListFor(const std::string& session_id) const;

    enum class Cancelled { kCancelled, kUnknown, kNotThisSession };
    // `session_id` set: only that session's schedule (a model cancels its
    // own); null: any (the person's command).
    Cancelled Cancel(const std::string& id, const std::string* session_id);

    // The session was deleted: its schedules go, with a log line. The count.
    std::size_t DropSession(const std::string& session_id);

    // Fires every schedule due now (and not waiting out a retry). Returns
    // the milliseconds until the next one is due, nullopt when none is
    // left. The timer thread's step; tests call it directly.
    std::optional<std::int64_t> RunDue();

    // Whether the keep-alive is held (tests).
    bool holding() const;

private:
    struct Pending {
        Schedule schedule;
        int attempts = 0;          // fires answered kRetry so far
        std::int64_t retry_at = 0;  // not before this; 0 when not retrying
    };

    Added Insert(Schedule schedule);
    // The prompt as it is delivered: a late one opens with a note.
    std::string Compose(const Schedule& schedule, std::int64_t now_ms) const;
    // After one fire: delivered, gone, retry or lost.
    void Apply(const Schedule& fired, const FireResult& result, std::int64_t now_ms);
    // A run is over (delivered, or given up): once -> removed, recurring ->
    // its next run after now.
    void AdvanceLocked(const std::string& id, std::int64_t now_ms);
    void RemoveLocked(const std::string& id);
    void UpdateHoldLocked();
    void Loop();

    ScheduleStore& store_;
    FireTarget& target_;
    const Clock& clock_;
    lifetime::PendingTaskService* pending_;
    common::Logger& logger_;

    mutable std::mutex mu_;
    std::condition_variable wake_;
    std::map<std::string, Pending> schedules_;  // by id
    std::uint64_t next_id_ = 1;
    std::unique_ptr<lifetime::PendingTask> hold_;
    bool changed_ = false;  // a schedule was added or removed: the timer looks again
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace minimal::scheduler
