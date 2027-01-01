#include "scheduler.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <exception>
#include <map>
#include <string>
#include <string_view>
#include <utility>

#include "cron.hpp"
#include "local_time.hpp"
#include "minimal/common/clock.hpp"
#include "policy.hpp"

namespace minimal::scheduler {

namespace {

constexpr const char* kIdPrefix = "sch-";
// What an operator reads in the pending-task listing.
constexpr const char* kHoldName = "scheduler: pending schedules";

std::int64_t Millis(std::chrono::milliseconds duration) { return duration.count(); }

std::int64_t ToSeconds(std::int64_t ms) { return common::MillisToSeconds(ms); }

// Fired well after it was due (the server was down, the machine asleep): the
// prompt says so, and its frame names when it was due.
bool IsLate(const Schedule& schedule, std::int64_t now_ms) {
    return now_ms - schedule.due_ms >= Millis(kLateAfter);
}

// The frame's attributes: which schedule, and -- only when it is late --
// when it was due. On time, the due minute is now, and says nothing.
std::map<std::string, std::string> FireMeta(const Schedule& schedule, std::int64_t now_ms) {
    std::map<std::string, std::string> meta{{"schedule", schedule.id}};
    if (IsLate(schedule, now_ms)) meta.emplace("due", FormatLocalMinute(schedule.due_ms));
    return meta;
}

// The number in "sch-<n>"; 0 for anything else.
std::uint64_t IdNumber(const std::string& id) {
    const std::string_view prefix = kIdPrefix;
    if (id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) return 0;
    std::uint64_t value = 0;
    const char* begin = id.data() + prefix.size();
    const char* end = id.data() + id.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    return ec == std::errc() && ptr == end ? value : 0;
}

// The next run of `cron` strictly after `after_ms`, in milliseconds.
std::optional<std::int64_t> NextRun(const std::string& cron, std::int64_t after_ms) {
    std::string error;
    const auto parsed = CronSchedule::Parse(cron, error);
    if (!parsed) return std::nullopt;
    const auto next = parsed->NextAfter(ToSeconds(after_ms));
    if (!next) return std::nullopt;
    return common::SecondsToMillis(*next);
}

}  // namespace

std::int64_t SystemClock::NowMillis() const { return common::NowMillis(); }

Scheduler::Scheduler(Deps deps)
    : store_(deps.store),
      target_(deps.target),
      clock_(deps.clock),
      pending_(deps.pending),
      logger_(deps.logger),
      timer_thread_(deps.timer_thread) {
    try {
        auto loaded = store_.Load(logger_);
        next_id_ = loaded.next_id;
        for (auto& schedule : loaded.schedules) {
            // Never below a stored id, whatever the counter says (a lost or
            // older counter row): a new id must not overwrite one.
            next_id_ = std::max(next_id_, IdNumber(schedule.id) + 1);
            const std::string id = schedule.id;
            schedules_.emplace(id, Pending{std::move(schedule)});
        }
    } catch (const std::exception& e) {
        store_unreadable_ = true;
        schedules_.clear();
        logger_.warn("scheduler: reading the stored schedules failed: {}; no new schedule is "
                     "taken until a restart reads them",
                     e.what());
    }
}

Scheduler::~Scheduler() { Stop(); }

void Scheduler::Start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (started_ || stop_) return;
    started_ = true;
    UpdateHoldLocked();
    if (timer_thread_) thread_ = std::thread([this] { Loop(); });
}

void Scheduler::Stop() {
    std::thread thread;
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
        UpdateHoldLocked();  // released: nothing fires from here on
        thread = std::move(thread_);
    }
    wake_.notify_all();
    if (thread.joinable()) thread.join();
}

Scheduler::Added Scheduler::AddOnce(const std::string& session_id, std::int64_t due_ms,
                                    const std::string& prompt) {
    const std::int64_t now = clock_.NowMillis();
    // The local time now, so the model can correct a time without a call
    // to ask for it.
    if (due_ms <= now) {
        return {std::nullopt, "that time is not in the future (local time now " +
                                  FormatLocalMinute(now) + ")"};
    }
    if (due_ms - now > Millis(kMaxHorizon)) {
        return {std::nullopt,
                "that is more than a year away (local time now " + FormatLocalMinute(now) + ")"};
    }
    Schedule schedule;
    schedule.session_id = session_id;
    schedule.prompt = prompt;
    schedule.created_ms = now;
    schedule.due_ms = due_ms;
    return Insert(std::move(schedule));
}

Scheduler::Added Scheduler::AddRecurring(const std::string& session_id, const std::string& cron,
                                         const std::string& prompt) {
    std::string error;
    const auto parsed = CronSchedule::Parse(cron, error);
    if (!parsed) return {std::nullopt, error};
    const std::int64_t now = clock_.NowMillis();
    const auto next = parsed->NextAfter(ToSeconds(now));
    if (!next) return {std::nullopt, "\"" + cron + "\" never fires"};
    Schedule schedule;
    schedule.session_id = session_id;
    schedule.prompt = prompt;
    schedule.cron = cron;
    schedule.created_ms = now;
    schedule.due_ms = common::SecondsToMillis(*next);
    return Insert(std::move(schedule));
}

Scheduler::Added Scheduler::Insert(Schedule schedule) {
    if (schedule.prompt.empty()) return {std::nullopt, "the prompt is empty"};
    if (store_unreadable_) {
        return {std::nullopt, "schedules cannot be kept right now; try again later"};
    }
    if (schedule.prompt.size() > kMaxPromptBytes) {
        return {std::nullopt, "the prompt is longer than " + std::to_string(kMaxPromptBytes) +
                                  " bytes; put the detail in a file and name it"};
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (schedules_.size() >= kMaxSchedules) {
        return {std::nullopt, "the server already holds " + std::to_string(kMaxSchedules) +
                                  " schedules, the most it keeps"};
    }
    const auto mine = std::count_if(schedules_.begin(), schedules_.end(), [&](const auto& entry) {
        return entry.second.schedule.session_id == schedule.session_id;
    });
    if (static_cast<std::size_t>(mine) >= kMaxSchedulesPerSession) {
        return {std::nullopt, "this session already has " +
                                  std::to_string(kMaxSchedulesPerSession) +
                                  " schedules, the most one keeps; cancel one first"};
    }
    while (schedules_.count(kIdPrefix + std::to_string(next_id_)) != 0) ++next_id_;
    schedule.id = kIdPrefix + std::to_string(next_id_);
    try {
        store_.SetNextId(next_id_ + 1);
        store_.Put(schedule);
    } catch (const std::exception& e) {
        logger_.warn("scheduler: storing schedule {} failed: {}", schedule.id, e.what());
        return {std::nullopt, "the schedule could not be stored"};
    }
    ++next_id_;
    schedules_.emplace(schedule.id, Pending{schedule});
    UpdateHoldLocked();
    changed_ = true;
    wake_.notify_all();
    return {std::move(schedule), ""};
}

std::vector<Schedule> Scheduler::List() const {
    std::vector<Schedule> out;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [id, pending] : schedules_) out.push_back(pending.schedule);
    }
    std::stable_sort(out.begin(), out.end(), [](const Schedule& a, const Schedule& b) {
        return a.due_ms < b.due_ms;
    });
    return out;
}

std::vector<Schedule> Scheduler::ListFor(const std::string& session_id) const {
    auto all = List();
    std::erase_if(all, [&](const Schedule& s) { return s.session_id != session_id; });
    return all;
}

Scheduler::Cancelled Scheduler::Cancel(const std::string& id, const std::string* session_id) {
    Schedule cancelled;
    {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = schedules_.find(id);
        if (it == schedules_.end()) return Cancelled::kUnknown;
        if (session_id != nullptr && it->second.schedule.session_id != *session_id) {
            return Cancelled::kNotThisSession;
        }
        cancelled = it->second.schedule;
        RemoveLocked(id);
        // A model that cancels its own knows it did. The person's cancel of
        // a schedule being fired waits for the fire (Apply).
        if (session_id != nullptr) return Cancelled::kCancelled;
        if (firing_.count(id) != 0) {
            cancelled_while_firing_[id] = std::move(cancelled);
            return Cancelled::kCancelled;
        }
    }
    // Outside the lock, like a fire.
    NotifyCancelled(cancelled);
    return Cancelled::kCancelled;
}

std::optional<Schedule> Scheduler::TakeCancelNoticeLocked(const std::string& id) {
    auto node = cancelled_while_firing_.extract(id);
    if (node.empty()) return std::nullopt;
    return std::move(node.mapped());
}

void Scheduler::NotifyCancelled(const Schedule& schedule) {
    const std::string content = "The user cancelled scheduled prompt " + schedule.id + " (\"" +
                                PromptPreview(schedule.prompt) + "\"): it will not run again.";
    FireResult result;
    try {
        result = target_.NotifyCancelled(schedule.session_id, content, {{"schedule", schedule.id}});
    } catch (const std::exception& e) {
        result = {FireOutcome::kLost, e.what()};
    } catch (...) {
        result = {FireOutcome::kLost, "an unknown error"};
    }
    if (result.outcome != FireOutcome::kDelivered) {
        logger_.debug("scheduler: session {} was not told that schedule {} was cancelled: {}",
                      schedule.session_id, schedule.id, result.detail);
    }
}

std::size_t Scheduler::DropSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> ids;
    for (const auto& [id, pending] : schedules_) {
        if (pending.schedule.session_id == session_id) ids.push_back(id);
    }
    for (const auto& id : ids) {
        logger_.info("scheduler: session {} was deleted; dropping schedule {}", session_id, id);
        RemoveLocked(id);
    }
    return ids.size();
}

bool Scheduler::holding() const {
    std::lock_guard<std::mutex> lock(mu_);
    return hold_ != nullptr;
}

std::optional<std::int64_t> Scheduler::RunDue() {
    const std::int64_t now = clock_.NowMillis();
    std::vector<Schedule> due;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (StoppingLocked()) return std::nullopt;
        for (const auto& [id, pending] : schedules_) {
            if (pending.schedule.due_ms <= now && pending.retry_at <= now &&
                firing_.count(id) == 0) {
                due.push_back(pending.schedule);
                firing_.insert(id);
            }
        }
    }
    for (std::size_t i = 0; i < due.size(); ++i) {
        const Schedule& schedule = due[i];
        {
            // Checked before each fire, not once a pass: a shutdown that
            // starts mid-pass leaves the rest to fire late at the next start
            // (and a person's cancel of one of them is told now).
            std::vector<Schedule> notices;
            bool stopping = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                stopping = StoppingLocked();
                for (std::size_t left = i; stopping && left < due.size(); ++left) {
                    firing_.erase(due[left].id);
                    if (auto notice = TakeCancelNoticeLocked(due[left].id)) {
                        notices.push_back(std::move(*notice));
                    }
                }
            }
            if (stopping) {
                for (const auto& notice : notices) NotifyCancelled(notice);
                return std::nullopt;
            }
        }
        // Read per fire, not once a pass: a fire before it may have taken a
        // while (a session reopened), and lateness, missed runs, the retry
        // deadline and the next run are all measured from now.
        const std::int64_t fire_now = clock_.NowMillis();
        // Everything that can throw is inside: the schedule must reach Apply,
        // which takes it out of firing_.
        FireResult result;
        try {
            result = target_.Fire(schedule.session_id, Compose(schedule, fire_now),
                                  FireMeta(schedule, fire_now));
        } catch (const std::exception& e) {
            result = {FireOutcome::kLost, e.what()};
        } catch (...) {
            result = {FireOutcome::kLost, "an unknown error"};
        }
        // A slow fire that asks for a retry waits kRetryDelay from when it
        // returned; everything else is as of when it started.
        Apply(schedule, result, fire_now, clock_.NowMillis());
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (StoppingLocked()) return std::nullopt;
    std::optional<std::int64_t> next;
    for (const auto& [id, pending] : schedules_) {
        const std::int64_t at = std::max(pending.schedule.due_ms, pending.retry_at);
        if (!next || at < *next) next = at;
    }
    if (!next) return std::nullopt;
    return std::max<std::int64_t>(*next - clock_.NowMillis(), 0);
}

std::string Scheduler::Compose(const Schedule& schedule, std::int64_t now_ms) const {
    if (!IsLate(schedule, now_ms)) return schedule.prompt;
    std::string note =
        "(This scheduled prompt is late: it was due at " + FormatLocalMinute(schedule.due_ms) + ".";
    if (schedule.recurring()) {
        // The runs it missed after that one, folded into this delivery.
        // Counted one past the cap, to tell "exactly the cap" from "more".
        int missed = 0;
        std::string error;
        if (const auto cron = CronSchedule::Parse(schedule.cron, error)) {
            auto run = cron->NextAfter(ToSeconds(schedule.due_ms));
            while (run && common::SecondsToMillis(*run) <= now_ms && missed <= kMaxMissedCounted) {
                ++missed;
                run = cron->NextAfter(*run);
            }
        }
        if (missed > 0) {
            const std::string count = missed > kMaxMissedCounted
                                          ? "More than " + std::to_string(kMaxMissedCounted)
                                          : std::to_string(missed);
            note += " " + count + (missed == 1 ? " later run was" : " later runs were") +
                    " missed too; this one stands for them all.";
        }
        note += " The schedule goes on from now.";
    }
    return note + ")\n\n" + schedule.prompt;
}

void Scheduler::Apply(const Schedule& fired, const FireResult& result, std::int64_t fired_ms,
                      std::int64_t done_ms) {
    std::optional<Schedule> cancelled;
    {
        std::lock_guard<std::mutex> lock(mu_);
        firing_.erase(fired.id);
        cancelled = TakeCancelNoticeLocked(fired.id);
        ApplyLocked(fired, result, fired_ms, done_ms);
    }
    // After the prompt it may have delivered, into the session the fire may
    // have reopened.
    if (cancelled) NotifyCancelled(*cancelled);
}

void Scheduler::ApplyLocked(const Schedule& fired, const FireResult& result,
                            std::int64_t fired_ms, std::int64_t done_ms) {
    const std::int64_t now_ms = fired_ms;
    const auto it = schedules_.find(fired.id);
    // Cancelled, or its session deleted, while it fired: nothing to move on.
    if (it == schedules_.end()) return;
    // The server began stopping while it fired: the session it landed in is
    // being ended, and may never read it. Kept as it was, it fires (late) at
    // the next start -- twice, if the session did read it first, which beats
    // never.
    if (StoppingLocked() && result.outcome != FireOutcome::kGone) {
        logger_.info("scheduler: the server is stopping; schedule {} fires again at the next "
                     "start",
                     fired.id);
        return;
    }
    switch (result.outcome) {
        case FireOutcome::kDelivered:
            logger_.info("scheduler: fired schedule {} into session {} (due {}{})", fired.id,
                         fired.session_id, FormatLocalMinute(fired.due_ms),
                         IsLate(fired, now_ms) ? ", late" : "");
            AdvanceLocked(fired.id, now_ms);
            break;
        case FireOutcome::kGone: {
            std::vector<std::string> ids;
            for (const auto& [id, pending] : schedules_) {
                if (pending.schedule.session_id == fired.session_id) ids.push_back(id);
            }
            for (const auto& id : ids) {
                logger_.warn("scheduler: session {} is gone ({}); dropping schedule {}",
                             fired.session_id, result.detail, id);
                RemoveLocked(id);
            }
            break;
        }
        case FireOutcome::kRetry:
            if (++it->second.attempts < kMaxFireAttempts) {
                it->second.retry_at =
                    done_ms + std::chrono::duration_cast<std::chrono::milliseconds>(kRetryDelay)
                                  .count();
                break;
            }
            logger_.warn("scheduler: schedule {} could not be delivered to session {} after {} "
                         "tries ({}); skipping this run",
                         fired.id, fired.session_id, it->second.attempts, result.detail);
            AdvanceLocked(fired.id, now_ms);
            break;
        case FireOutcome::kLost:
            logger_.warn("scheduler: schedule {} could not be delivered to session {} ({}); "
                         "skipping this run",
                         fired.id, fired.session_id, result.detail);
            AdvanceLocked(fired.id, now_ms);
            break;
    }
}

void Scheduler::AdvanceLocked(const std::string& id, std::int64_t now_ms) {
    auto& pending = schedules_.at(id);
    if (!pending.schedule.recurring()) {
        RemoveLocked(id);
        return;
    }
    const auto next = NextRun(pending.schedule.cron, std::max(now_ms, pending.schedule.due_ms));
    if (!next) {
        logger_.warn("scheduler: schedule {} (\"{}\") has no further run; dropping it", id,
                     pending.schedule.cron);
        RemoveLocked(id);
        return;
    }
    pending.schedule.due_ms = *next;
    pending.attempts = 0;
    pending.retry_at = 0;
    try {
        store_.Put(pending.schedule);
    } catch (const std::exception& e) {
        // Kept in memory: it still fires while this server runs.
        logger_.warn("scheduler: storing schedule {}'s next run failed: {}", id, e.what());
    }
}

void Scheduler::RemoveLocked(const std::string& id) {
    schedules_.erase(id);
    try {
        store_.Remove(id);
    } catch (const std::exception& e) {
        logger_.warn("scheduler: removing schedule {} from the store failed: {}", id, e.what());
    }
    UpdateHoldLocked();
    changed_ = true;
    wake_.notify_all();
}

void Scheduler::UpdateHoldLocked() {
    if (!started_ || stop_ || schedules_.empty()) {
        hold_.reset();
    } else if (hold_ == nullptr && pending_ != nullptr) {
        hold_ = pending_->Begin(kHoldName);
    }
}

bool Scheduler::StoppingLocked() const {
    // The server is stopping: its sessions are being ended, and a prompt
    // staged now would die with them. Left as it is, it fires late at the
    // next start.
    return stop_ || (hold_ != nullptr && hold_->cancel_requested());
}

void Scheduler::Loop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stop_) {
        changed_ = false;
        lock.unlock();
        std::optional<std::int64_t> next;
        try {
            next = RunDue();
        } catch (const std::exception& e) {
            logger_.warn("scheduler: a pass over the schedules failed: {}", e.what());
        } catch (...) {
            logger_.warn("scheduler: a pass over the schedules failed");
        }
        lock.lock();
        if (stop_) break;
        if (changed_) continue;
        // Never longer than a slice: the wait is monotonic, the due times are
        // wall-clock, and the two part ways while the machine sleeps.
        // With no schedule there is nothing to notice: an insert wakes it.
        if (schedules_.empty()) {
            wake_.wait(lock, [this] { return stop_ || changed_; });
            continue;
        }
        auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(kWakeSlice);
        if (next) wait = std::min(wait, std::chrono::milliseconds(*next));
        wake_.wait_for(lock, wait, [this] { return stop_ || changed_; });
    }
}

}  // namespace minimal::scheduler
