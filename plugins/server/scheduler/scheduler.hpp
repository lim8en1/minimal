#pragma once

// The scheduler: the schedules, the timer that fires them, and the hold that
// keeps the server up while any is pending.
//
// KEEP-ALIVE. While it is started and at least one schedule exists the
// scheduler holds one core.pending_tasks task (lifetime/pending_task_service.hpp)
// -- the same hold a starting server's "awaiting first client" is -- so the
// idle exit waits for the schedule as it waits for a client. The hold goes
// when the last schedule does: after its prompt is delivered (by then the
// session holds the server itself -- a staged prompt keeps it from settling
// -- until its turn is done, or, paused, until the prompt is written into its
// transcript for the resume to answer), or when it is cancelled, given up or dropped
// with its session; and at Stop(). Never before Start(): a scheduler whose
// timer never runs must not keep the server up for prompts it cannot fire.
//
// FIRING. A due schedule is handed to its FireTarget outside the lock (a
// reopen builds a session); a one-time schedule is removed once delivered, a
// recurring one moves to its next run after NOW, so runs it missed are not
// replayed one by one (the catch-up rule: a late run fires once, saying so,
// and the schedule continues from now). A schedule whose session is gone is
// dropped; one the server could not take yet is retried, a bounded number
// of times. Once the server is shutting down nothing fires: what comes due
// then fires late at the next start, and so does one whose fire was under
// way as the stop began. A schedule is fired by one pass at a time.
//
// Thread-safe. The timer thread is Start()ed by the plugin; tests start one
// without its thread and drive RunDue() themselves on a clock of their own.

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
// reaper closed it. `meta` are the frame's attributes (schedule, due).
class FireTarget {
public:
    virtual ~FireTarget() = default;
    virtual FireResult Fire(const std::string& session_id, const std::string& content,
                            const std::map<std::string, std::string>& meta) = 0;
    // The person cancelled one of the session's schedules: a notice, so its
    // model stops counting on it. Into the live session only -- one the
    // reaper closed is not reopened for a notice (its model learns what is
    // left from list_schedules). kDelivered, or kLost with why.
    virtual FireResult NotifyCancelled(const std::string& session_id, const std::string& content,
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
        // False: Start() holds the server but runs no timer thread; the
        // caller drives RunDue() (tests).
        bool timer_thread = true;
    };
    // Loads the stored schedules. Holds nothing until Start().
    explicit Scheduler(Deps deps);
    ~Scheduler();

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    // Start: the hold (while any schedule exists) and the timer thread.
    // Stop: neither, for good -- nothing fires after it. Idempotent both ways.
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
    // own); null: any (the person's command), and the session that set it
    // is told (FireTarget::NotifyCancelled) -- else its model goes on
    // believing the schedule pending. One a pass is firing is told once
    // that fire is over: its prompt may still land, and the notice that
    // says "no more" must come after it, into the session the fire reopened.
    Cancelled Cancel(const std::string& id, const std::string* session_id);

    // The session was deleted: its schedules go, with a log line. The count.
    std::size_t DropSession(const std::string& session_id);

    // Fires every schedule due now (and not waiting out a retry, nor being
    // fired by another pass). Returns the milliseconds until the next one is
    // due, nullopt when none is left or the server is stopping. The timer
    // thread's step; tests call it directly.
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
    // Tells the schedule's session that the person cancelled it.
    void NotifyCancelled(const Schedule& schedule);
    // The prompt as it is delivered: a late one opens with a note.
    std::string Compose(const Schedule& schedule, std::int64_t now_ms) const;
    // After one fire: delivered, gone, retry or lost; then the person's
    // cancel of it, if one came while it fired. `fired_ms` is when the fire
    // started -- what its prompt was composed at, so lateness and the next
    // run agree with the late note -- and `done_ms` when it returned, which
    // a retry's delay runs from.
    void Apply(const Schedule& fired, const FireResult& result, std::int64_t fired_ms,
               std::int64_t done_ms);
    void ApplyLocked(const Schedule& fired, const FireResult& result, std::int64_t fired_ms,
                     std::int64_t done_ms);
    // The fire of `id` is over (or will not happen): the person's cancel that
    // waited for it, if any.
    std::optional<Schedule> TakeCancelNoticeLocked(const std::string& id);
    // A run is over (delivered, or given up): once -> removed, recurring ->
    // its next run after now.
    void AdvanceLocked(const std::string& id, std::int64_t now_ms);
    void RemoveLocked(const std::string& id);
    void UpdateHoldLocked();
    // Stopped, or the server is shutting down: nothing more fires.
    bool StoppingLocked() const;
    void Loop();

    ScheduleStore& store_;
    FireTarget& target_;
    const Clock& clock_;
    lifetime::PendingTaskService* pending_;
    common::Logger& logger_;
    const bool timer_thread_;

    mutable std::mutex mu_;
    std::condition_variable wake_;
    std::map<std::string, Pending> schedules_;  // by id
    std::set<std::string> firing_;  // ids a pass is firing now
    // Cancelled by the person while a pass fired them: told when the fire
    // is over (Cancel).
    std::map<std::string, Schedule> cancelled_while_firing_;
    std::uint64_t next_id_ = 1;
    // The stored schedules could not be read: a new one could overwrite one
    // of them under its id, so none is taken.
    bool store_unreadable_ = false;
    std::unique_ptr<lifetime::PendingTask> hold_;
    bool changed_ = false;  // a schedule was added or removed: the timer looks again
    bool started_ = false;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace minimal::scheduler
