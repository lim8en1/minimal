// The scheduler plugin: its cron grammar, its local times, the scheduler
// that fires schedules (on a clock the test sets), the hold that keeps the
// server up, the tools and commands, and delivery into real sessions --
// live, busy, reaped and deleted.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "fakes.hpp"
#include "minimal/agent/session.hpp"
#include "minimal/agent/session_launch.hpp"
#include "minimal/agent/session_registry.hpp"
#include "minimal/agent/session_support.hpp"
#include "minimal/agent/signal_router.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/lifetime/pending_tasks.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/plugins/service_registry.hpp"
#include "minimal/rpc/call_gate.hpp"
#include "minimal/rpc/server_housekeeping.hpp"
#include "minimal/rpc/session_wiring.hpp"
#include "minimal/testing/env_guard.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "scheduler/cron.hpp"
#include "scheduler/local_time.hpp"
#include "scheduler/permission.hpp"
#include "scheduler/policy.hpp"
#include "scheduler/schedule_commands.hpp"
#include "scheduler/schedule_tools.hpp"
#include "scheduler/scheduler.hpp"
#include "scheduler/session_fire_target.hpp"

using namespace minimal;
using namespace minimal::scheduler;
using namespace std::chrono_literals;
using Catch::Matchers::ContainsSubstring;

namespace {

// A local wall-clock time as Unix seconds, through the same mktime the
// scheduler uses: what "9:00 local" is, whatever the machine's time zone.
std::int64_t LocalSeconds(int year, int month, int day, int hour, int minute) {
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&tm));
}

std::int64_t LocalMillis(int year, int month, int day, int hour, int minute) {
    return LocalSeconds(year, month, day, hour, minute) * 1000;
}

CronSchedule Cron(const std::string& text) {
    std::string error;
    auto cron = CronSchedule::Parse(text, error);
    INFO(text << ": " << error);
    REQUIRE(cron.has_value());
    return *cron;
}

std::string CronError(const std::string& text) {
    std::string error;
    const auto cron = CronSchedule::Parse(text, error);
    CHECK_FALSE(cron.has_value());
    return error;
}

class ManualClock final : public Clock {
public:
    explicit ManualClock(std::int64_t now_ms) : now_(now_ms) {}
    std::int64_t NowMillis() const override { return now_.load(); }
    void Set(std::int64_t now_ms) { now_.store(now_ms); }
    void Advance(std::chrono::milliseconds by) { now_.fetch_add(by.count()); }

private:
    std::atomic<std::int64_t> now_;
};

// Records every fire and answers with the outcome the test set.
class RecordingTarget final : public FireTarget {
public:
    struct Fired {
        std::string session_id;
        std::string content;
        std::map<std::string, std::string> meta;
    };

    FireResult Fire(const std::string& session_id, const std::string& content,
                    const std::map<std::string, std::string>& meta) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            fired_.push_back({session_id, content, meta});
        }
        // Outside the lock: it may cancel, which sends a notice here.
        if (during) during();
        return outcome;
    }

    FireResult NotifyCancelled(const std::string& session_id, const std::string& content,
                               const std::map<std::string, std::string>& meta) override {
        std::lock_guard<std::mutex> lock(mu_);
        notices_.push_back({session_id, content, meta});
        if (notice_throws) throw std::runtime_error("the target broke");
        return notice_outcome;
    }

    std::vector<Fired> fired() const {
        std::lock_guard<std::mutex> lock(mu_);
        return fired_;
    }

    std::vector<Fired> notices() const {
        std::lock_guard<std::mutex> lock(mu_);
        return notices_;
    }

    FireResult outcome{FireOutcome::kDelivered, ""};
    FireResult notice_outcome{FireOutcome::kDelivered, ""};
    bool notice_throws = false;
    std::function<void()> during;

private:
    mutable std::mutex mu_;
    std::vector<Fired> fired_;
    std::vector<Fired> notices_;
};

// A scheduler over real plugin storage, a test clock and a recording target.
struct Harness {
    explicit Harness(std::int64_t now_ms = LocalMillis(2027, 1, 1, 10, 0)) : clock(now_ms) {
        Rebuild();
    }

    // A server restart: a new scheduler over the same store, started as the
    // plugin starts it -- without its timer thread unless asked: the tests
    // drive RunDue() themselves.
    void Rebuild(bool timer_thread = false) {
        scheduler.reset();
        scheduler = std::make_unique<Scheduler>(Scheduler::Deps{
            store, target, clock, &pending, common::DefaultLogger(), timer_thread});
        scheduler->Start();
    }

    testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugins.db"};
    ScheduleStore store{&storage};
    RecordingTarget target;
    ManualClock clock;
    lifetime::PendingTasks pending;
    std::unique_ptr<Scheduler> scheduler;
};

Schedule MustAdd(const Scheduler::Added& added) {
    INFO(added.error);
    REQUIRE(added.schedule.has_value());
    return *added.schedule;
}

}  // namespace

// --- cron ---------------------------------------------------------------------

TEST_CASE("cron: the grammar's forms parse, and the mistakes say what is wrong",
          "[scheduler][cron]") {
    for (const char* ok : {"* * * * *", "*/15 * * * *", "0 9 * * 1-5", "0,30 8-18/2 * * *",
                           "5 4 1 jan,jul *", "0 12 * * sun", "0 12 * * 7", "0 0 1-7 * MON",
                           "@daily", "@hourly", "@weekly", "@monthly", "@yearly", "@annually",
                           "@midnight", "  0 9 * * *  ", "10/20 * * * *"}) {
        (void)Cron(ok);
    }
    CHECK_THAT(CronError("* * * *"), ContainsSubstring("5 fields"));
    CHECK_THAT(CronError("* * * * * *"), ContainsSubstring("5 fields"));
    CHECK_THAT(CronError("60 * * * *"), ContainsSubstring("outside 0-59"));
    CHECK_THAT(CronError("* 24 * * *"), ContainsSubstring("outside 0-23"));
    CHECK_THAT(CronError("* * 0 * *"), ContainsSubstring("outside 1-31"));
    CHECK_THAT(CronError("* * * 13 *"), ContainsSubstring("outside 1-12"));
    CHECK_THAT(CronError("* * * * 8"), ContainsSubstring("outside 0-7"));
    CHECK_THAT(CronError("30-10 * * * *"), ContainsSubstring("low to high"));
    CHECK_THAT(CronError("*/0 * * * *"), ContainsSubstring("step"));
    CHECK_THAT(CronError("*/x * * * *"), ContainsSubstring("step"));
    CHECK_THAT(CronError("1,,2 * * * *"), ContainsSubstring("empty item"));
    CHECK_THAT(CronError("x * * * *"), ContainsSubstring("not a value"));
    CHECK_THAT(CronError("* * * foo *"), ContainsSubstring("not a value"));
    CHECK_THAT(CronError("@often"), ContainsSubstring("unknown macro"));
    // N/STEP's start is checked too, not only its end.
    CHECK_THAT(CronError("60/1,5 * * * *"), ContainsSubstring("outside 0-59"));
    CHECK_THAT(CronError("99/2 * * * *"), ContainsSubstring("outside 0-59"));
    CHECK_THAT(CronError("* * * * 8/1"), ContainsSubstring("outside 0-7"));
    // February 30 and April 31 never come.
    CHECK_THAT(CronError("0 0 30 2 *"), ContainsSubstring("never fires"));
    CHECK_THAT(CronError("0 0 31 4 *"), ContainsSubstring("never fires"));
}

TEST_CASE("cron: the next run is the first matching minute strictly after", "[scheduler][cron]") {
    // 2027-01-01 is a Friday.
    const auto at = [](int y, int mo, int d, int h, int mi) { return LocalSeconds(y, mo, d, h, mi); };
    CHECK(Cron("*/15 * * * *").NextAfter(at(2027, 1, 1, 10, 7)) == at(2027, 1, 1, 10, 15));
    // Strictly after: a run at exactly `after` is the next one, not this.
    CHECK(Cron("30 10 * * *").NextAfter(at(2027, 1, 1, 10, 30)) == at(2027, 1, 2, 10, 30));
    // Weekdays: Friday past nine goes to Monday.
    CHECK(Cron("0 9 * * 1-5").NextAfter(at(2027, 1, 1, 10, 0)) == at(2027, 1, 4, 9, 0));
    // Names, and 7 is Sunday like 0.
    CHECK(Cron("0 12 * * sun").NextAfter(at(2027, 1, 1, 0, 0)) == at(2027, 1, 3, 12, 0));
    CHECK(Cron("0 12 * * 7").NextAfter(at(2027, 1, 1, 0, 0)) == at(2027, 1, 3, 12, 0));
    CHECK(Cron("0 0 1 jul *").NextAfter(at(2027, 1, 1, 0, 0)) == at(2027, 7, 1, 0, 0));
    // Both day fields restricted: either matches (the 13th, or a Friday).
    CHECK(Cron("0 0 13 * 5").NextAfter(at(2027, 1, 1, 12, 0)) == at(2027, 1, 8, 0, 0));
    CHECK(Cron("0 0 13 * 4").NextAfter(at(2027, 1, 8, 12, 0)) == at(2027, 1, 13, 0, 0));
    // One restricted: both must (the 13th only, whatever the weekday).
    CHECK(Cron("0 0 13 * *").NextAfter(at(2027, 1, 1, 12, 0)) == at(2027, 1, 13, 0, 0));
    // A star with a step is still unrestricted for that rule.
    CHECK(Cron("0 0 13 * */1").NextAfter(at(2027, 1, 1, 12, 0)) == at(2027, 1, 13, 0, 0));
    // February 29: the next leap year.
    CHECK(Cron("0 0 29 2 *").NextAfter(at(2027, 3, 1, 0, 0)) == at(2028, 2, 29, 0, 0));
    // N/STEP runs from N to the field's end.
    CHECK(Cron("50/5 * * * *").NextAfter(at(2027, 1, 1, 10, 52)) == at(2027, 1, 1, 10, 55));
    CHECK(Cron("50/5 * * * *").NextAfter(at(2027, 1, 1, 10, 55)) == at(2027, 1, 1, 11, 50));
    // A step past the range is the start alone, however large.
    CHECK(Cron("5/2147483647 * * * *").NextAfter(at(2027, 1, 1, 10, 0)) == at(2027, 1, 1, 10, 5));
    CHECK(Cron("5/2147483647 * * * *").NextAfter(at(2027, 1, 1, 10, 5)) == at(2027, 1, 1, 11, 5));
    // Macros mean what they stand for.
    CHECK(Cron("@monthly").NextAfter(at(2027, 1, 15, 0, 0)) == at(2027, 2, 1, 0, 0));
    CHECK(Cron("@hourly").NextAfter(at(2027, 1, 1, 10, 0)) == at(2027, 1, 1, 11, 0));
}

namespace {

// TZ for a scope; tzset() again once it is restored, so later tests see the
// machine's own zone.
struct TimeZone {
    struct Reset {
        ~Reset() { tzset(); }
    } reset;
    testing::ScopedEnv env;
    explicit TimeZone(const char* zone) : env("TZ", zone) { tzset(); }
};

// The runs of `cron` on one local date.
int RunsOn(const CronSchedule& cron, int year, int month, int day) {
    const auto from = LocalSeconds(year, month, day, 0, 0) - 1;
    const auto to = LocalSeconds(year, month, day + 1, 0, 0);
    int runs = 0;
    for (auto run = cron.NextAfter(from); run && *run < to; run = cron.NextAfter(*run)) ++runs;
    return runs;
}

}  // namespace

TEST_CASE("cron: a daylight-saving night runs a daily time once", "[scheduler][cron]") {
    const TimeZone zone("America/New_York");
    // The zone took: winter and summer are five and four hours behind UTC.
    REQUIRE(LocalSeconds(2027, 1, 15, 12, 0) - LocalSeconds(2027, 7, 15, 12, 0) ==
            -181LL * 24 * 3600 + 3600);
    // 2027-03-14 02:00 becomes 03:00: 02:30 does not exist, and runs once,
    // moved by the jump to 03:30 EDT (07:30 UTC).
    CHECK(RunsOn(Cron("30 2 * * *"), 2027, 3, 14) == 1);
    CHECK(Cron("30 2 * * *").NextAfter(LocalSeconds(2027, 3, 13, 12, 0)) ==
          LocalSeconds(2027, 3, 14, 3, 30));
    CHECK(LocalSeconds(2027, 3, 14, 3, 30) % 86400 == (7 * 3600 + 30 * 60));
    CHECK(Cron("30 2 * * *").NextAfter(LocalSeconds(2027, 3, 14, 12, 0)) ==
          LocalSeconds(2027, 3, 15, 2, 30));
    // 2027-11-07 02:00 becomes 01:00 again: 01:30 happens twice, runs once.
    CHECK(RunsOn(Cron("30 1 * * *"), 2027, 11, 7) == 1);
    CHECK(RunsOn(Cron("30 1 * * *"), 2027, 11, 8) == 1);
}

TEST_CASE("cron: a half-hour jump does not put a moved run before a real one",
          "[scheduler][cron][regression]") {
    const TimeZone zone("Australia/Lord_Howe");
    // The zone took: summer is half an hour ahead of winter.
    REQUIRE(LocalSeconds(2027, 7, 15, 12, 0) - LocalSeconds(2027, 1, 15, 12, 0) ==
            181LL * 24 * 3600 + 1800);
    // 2027-10-03 02:00 becomes 02:30. 02:20 does not exist and moves to
    // 02:50; 02:45 is real and comes first -- it used to be skipped.
    const auto cron = Cron("20,45 2 * * *");
    const auto first = cron.NextAfter(LocalSeconds(2027, 10, 2, 12, 0));
    CHECK(first == LocalSeconds(2027, 10, 3, 2, 45));
    REQUIRE(first.has_value());
    CHECK(cron.NextAfter(*first) == *first + 5 * 60);  // then the moved 02:20
}

TEST_CASE("local time: \"YYYY-MM-DD HH:MM\" only, and only dates that exist",
          "[scheduler][time]") {
    std::string error;
    CHECK(ParseLocalMinute("2027-01-15 09:30", error) == LocalMillis(2027, 1, 15, 9, 30));
    CHECK(ParseLocalMinute("2027-01-15T09:30", error) == LocalMillis(2027, 1, 15, 9, 30));
    CHECK(FormatLocalMinute(LocalMillis(2027, 1, 15, 9, 30)) == "2027-01-15 09:30");
    for (const char* bad : {"2027-1-15 09:30", "2027-01-15 9:30", "2027-01-15", "tomorrow",
                            "2027-01-15 09:30:00", "2027-01-15T09:30Z", ""}) {
        error.clear();
        CHECK_FALSE(ParseLocalMinute(bad, error).has_value());
        CHECK_THAT(error, ContainsSubstring("YYYY-MM-DD HH:MM"));
    }
    for (const char* missing : {"2027-02-30 10:00", "2027-13-01 10:00", "2027-01-15 24:00",
                                "2027-01-15 10:60"}) {
        error.clear();
        CHECK_FALSE(ParseLocalMinute(missing, error).has_value());
        CHECK_THAT(error, ContainsSubstring("not a date and time that exists"));
    }
}

TEST_CASE("a listed prompt is one safe line", "[scheduler]") {
    // C1 controls (U+009B is a one-character CSI) fold like C0 ones; bad
    // UTF-8 becomes U+FFFD.
    CHECK(PromptPreview("a\xC2\x9B" "b\x1B[2Jc") == "a b [2Jc");
    CHECK(PromptPreview("bad \xFF byte") == "bad \xEF\xBF\xBD byte");
    CHECK(PromptPreview("first\nsecond") == "first ...");
    CHECK(PromptPreview("only\n\n  ") == "only");
    CHECK(PromptPreview("\nbelow") == "...");
    const std::string long_line(kListedPromptChars + 5, 'x');
    CHECK(PromptPreview(long_line) == std::string(kListedPromptChars, 'x').append("..."));

    // The cron text too: any whitespace separates its fields, a newline or
    // an ESC's neighbours included, and the line stays one line.
    Schedule recurring;
    recurring.cron = "0 9\n* * \x1b*";
    recurring.due_ms = LocalMillis(2027, 1, 15, 9, 0);
    CHECK(WhenLine(recurring).find_first_of("\n\x1b") == std::string::npos);
}

// --- the scheduler -------------------------------------------------------------

TEST_CASE("a one-time schedule fires once into its session, then is gone", "[scheduler]") {
    Harness h;
    const auto due = h.clock.NowMillis() + 10 * 60 * 1000;
    const auto mine = MustAdd(h.scheduler->AddOnce("s1", due, "check the build"));
    const auto theirs = MustAdd(h.scheduler->AddOnce("s2", due + 60'000, "water the plants"));
    CHECK(mine.id == "sch-1");
    CHECK(theirs.id == "sch-2");

    // Not yet: nothing fires, and the wait is until the first due.
    CHECK(h.scheduler->RunDue() == std::optional<std::int64_t>(10 * 60 * 1000));
    CHECK(h.target.fired().empty());

    h.clock.Set(due);
    h.scheduler->RunDue();
    auto fired = h.target.fired();
    REQUIRE(fired.size() == 1);
    CHECK(fired[0].session_id == "s1");
    CHECK(fired[0].content == "check the build");  // on time: no late note
    CHECK(fired[0].meta.at("schedule") == "sch-1");
    CHECK_FALSE(fired[0].meta.contains("due"));    // on time: its due minute is now
    CHECK(h.scheduler->ListFor("s1").empty());

    // Once: a later pass does not fire it again.
    h.clock.Advance(30s);
    h.scheduler->RunDue();
    CHECK(h.target.fired().size() == 1);

    h.clock.Set(due + 60'000);
    h.scheduler->RunDue();
    fired = h.target.fired();
    REQUIRE(fired.size() == 2);
    CHECK(fired[1].session_id == "s2");
    CHECK(h.scheduler->List().empty());
}

TEST_CASE("a recurring schedule fires at each run and moves to the next", "[scheduler]") {
    Harness h(LocalMillis(2027, 1, 1, 10, 7));
    const auto every = MustAdd(h.scheduler->AddRecurring("s1", "*/15 * * * *", "poll the queue"));
    CHECK(every.due_ms == LocalMillis(2027, 1, 1, 10, 15));
    CHECK(every.recurring());

    for (int run = 0; run < 3; ++run) {
        h.clock.Set(LocalMillis(2027, 1, 1, 10, 15 + 15 * run));
        h.scheduler->RunDue();
    }
    const auto fired = h.target.fired();
    REQUIRE(fired.size() == 3);
    for (const auto& one : fired) {
        CHECK(one.session_id == "s1");
        CHECK(one.content == "poll the queue");
    }
    const auto left = h.scheduler->ListFor("s1");
    REQUIRE(left.size() == 1);
    CHECK(left[0].due_ms == LocalMillis(2027, 1, 1, 11, 0));
}

TEST_CASE("a pending schedule holds the server; the hold goes once none is left",
          "[scheduler][keepalive]") {
    Harness h;
    CHECK_FALSE(h.scheduler->holding());
    CHECK(h.pending.Count() == 0);
    const auto due = h.clock.NowMillis() + 60'000;
    MustAdd(h.scheduler->AddOnce("s1", due, "a"));
    const auto recurring = MustAdd(h.scheduler->AddRecurring("s1", "0 * * * *", "b"));
    CHECK(h.scheduler->holding());
    REQUIRE(h.pending.Count() == 1);  // one hold, however many schedules
    CHECK(h.pending.Snapshot().front().name == "scheduler: pending schedules");

    // The hold outlives the delivery: it is dropped only after the fire, by
    // which time the session holds the server itself.
    bool held_while_firing = false;
    h.target.during = [&] { held_while_firing = h.pending.Count() == 1; };
    CHECK(h.scheduler->Cancel(recurring.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(h.scheduler->holding());
    h.clock.Set(due);
    h.scheduler->RunDue();
    CHECK(held_while_firing);
    CHECK_FALSE(h.scheduler->holding());
    CHECK(h.pending.Count() == 0);

    // A restart with stored schedules holds from the start.
    const auto again = MustAdd(h.scheduler->AddRecurring("s1", "0 * * * *", "b"));
    h.Rebuild();
    CHECK(h.scheduler->holding());
    // Cancelling the last one lets go at once.
    CHECK(h.scheduler->Cancel(again.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(h.pending.Count() == 0);

    // Stop lets go too, schedules or not: nothing fires after it.
    MustAdd(h.scheduler->AddOnce("s1", h.clock.NowMillis() + 60'000, "c"));
    REQUIRE(h.pending.Count() == 1);
    h.scheduler->Stop();
    CHECK(h.pending.Count() == 0);
    h.clock.Advance(1min);
    CHECK_FALSE(h.scheduler->RunDue().has_value());
    CHECK(h.target.fired().size() == 1);
}

TEST_CASE("a scheduler that never started holds nothing", "[scheduler][keepalive]") {
    // A host that never starts the timer (no session observers): stored
    // schedules must not keep the server up for prompts nothing fires.
    Harness h;
    MustAdd(h.scheduler->AddRecurring("s1", "@daily", "a"));
    REQUIRE(h.scheduler->holding());
    Scheduler idle(Scheduler::Deps{h.store, h.target, h.clock, &h.pending,
                                   common::DefaultLogger(), false});
    h.scheduler.reset();
    CHECK(idle.List().size() == 1);
    CHECK_FALSE(idle.holding());
    CHECK(h.pending.Count() == 0);
}

TEST_CASE("one pass fires a schedule: a second pass meanwhile skips it", "[scheduler]") {
    Harness h;
    const auto due = h.clock.NowMillis() + 60'000;
    MustAdd(h.scheduler->AddOnce("s1", due, "a"));
    h.clock.Set(due);
    // The timer's pass and another at once: the fire's own call runs a
    // second pass, which finds the schedule taken.
    bool inside = false;
    h.target.during = [&] {
        if (inside) return;  // the second pass's fire, if it made one
        inside = true;
        h.scheduler->RunDue();
    };
    h.scheduler->RunDue();
    CHECK(h.target.fired().size() == 1);
    CHECK(h.scheduler->List().empty());
}

TEST_CASE("the idle exit waits for a pending schedule, and exits once it fired",
          "[scheduler][keepalive]") {
    // The real idle exit over the real pending-task registry: the schedule
    // holds the server the way a client or a running task does.
    Harness h;
    rpc::CallGate gate;
    bool session_holds = false;
    int exits = 0;
    rpc::ServerHousekeeping::Config config;
    config.idle_grace = 1s;
    config.gate = &gate;
    config.tasks = &h.pending;
    config.first_client_wait = 30s;
    config.holds = [&] { return session_holds; };
    config.on_exit = [&] { ++exits; };
    config.periodic_checkpoint = [] {};
    config.tick = std::chrono::hours(1);
    const auto start = std::chrono::steady_clock::now();
    rpc::ServerHousekeeping housekeeping(config);
    { const auto first = gate.Admit(); }  // the client came, scheduled, and left

    const auto due = h.clock.NowMillis() + 3600 * 1000;
    MustAdd(h.scheduler->AddOnce("s1", due, "later"));
    for (int i = 0; i <= 120; ++i) housekeeping.Tick(start + std::chrono::seconds(i * 30));
    CHECK(exits == 0);

    // It fires: the session it woke holds the server while it works ...
    h.target.during = [&] { session_holds = true; };
    h.clock.Set(due);
    h.scheduler->RunDue();
    REQUIRE(h.target.fired().size() == 1);
    CHECK(h.pending.Count() == 0);
    housekeeping.Tick(start + 3601s);
    housekeeping.Tick(start + 3700s);
    CHECK(exits == 0);
    // ... and once it is done, nothing is left: the server exits by the
    // normal idle rules.
    session_holds = false;
    housekeeping.Tick(start + 3701s);
    housekeeping.Tick(start + 3702s + 100ms);
    CHECK(exits == 1);
}

TEST_CASE("nothing fires once the server is shutting down", "[scheduler][keepalive]") {
    Harness h;
    const auto due = h.clock.NowMillis() + 60'000;
    MustAdd(h.scheduler->AddOnce("s1", due, "a"));
    h.pending.CancelAll();
    h.clock.Set(due);
    h.scheduler->RunDue();
    CHECK(h.target.fired().empty());
    CHECK(h.scheduler->List().size() == 1);  // kept: it fires late at the next start
}

TEST_CASE("a shutdown that starts mid-pass leaves the rest of the pass unfired",
          "[scheduler][keepalive]") {
    Harness h;
    const auto due = h.clock.NowMillis() + 60'000;
    MustAdd(h.scheduler->AddOnce("s1", due, "a"));
    MustAdd(h.scheduler->AddOnce("s2", due, "b"));
    h.target.during = [&] { h.pending.CancelAll(); };
    h.clock.Set(due);
    CHECK_FALSE(h.scheduler->RunDue().has_value());
    CHECK(h.target.fired().size() == 1);
    // Both kept: the one under way as the stop began landed in a session
    // being ended, so it fires again (late) at the next start, as the other.
    CHECK(h.scheduler->List().size() == 2);
}

TEST_CASE("a run missed while the server was down fires once, late, saying when it was due",
          "[scheduler][catchup]") {
    Harness h(LocalMillis(2027, 1, 1, 10, 0));
    const auto once = MustAdd(h.scheduler->AddOnce("s1", LocalMillis(2027, 1, 1, 10, 30), "once"));
    const auto hourly = MustAdd(h.scheduler->AddRecurring("s2", "0 * * * *", "hourly"));
    CHECK(hourly.due_ms == LocalMillis(2027, 1, 1, 11, 0));

    // The server goes down at 10:05 and comes back at 15:20.
    h.clock.Set(LocalMillis(2027, 1, 1, 15, 20));
    h.Rebuild();
    h.scheduler->RunDue();
    const auto fired = h.target.fired();
    REQUIRE(fired.size() == 2);
    std::map<std::string, std::string> by_session;
    std::map<std::string, std::map<std::string, std::string>> meta_by_session;
    for (const auto& one : fired) {
        by_session[one.session_id] = one.content;
        meta_by_session[one.session_id] = one.meta;
    }
    // A late one's frame names when it was due, beside the note.
    CHECK(meta_by_session["s1"].at("due") == "2027-01-01 10:30");
    CHECK(meta_by_session["s2"].at("due") == "2027-01-01 11:00");

    CHECK_THAT(by_session["s1"],
               ContainsSubstring("(This scheduled prompt is late: it was due at 2027-01-01 10:30.)"));
    CHECK_THAT(by_session["s1"], ContainsSubstring("\n\nonce"));
    // 11:00 is the run delivered; 12, 13, 14 and 15:00 were missed too, and
    // fold into it -- one delivery, not five.
    CHECK_THAT(by_session["s2"], ContainsSubstring("it was due at 2027-01-01 11:00."));
    CHECK_THAT(by_session["s2"],
               ContainsSubstring("4 later runs were missed too; this one stands for them all."));
    CHECK_THAT(by_session["s2"], ContainsSubstring("The schedule goes on from now."));

    // The one-time schedule is done; the recurring one goes on from now.
    const auto left = h.scheduler->List();
    REQUIRE(left.size() == 1);
    CHECK(left[0].id == hourly.id);
    CHECK(left[0].due_ms == LocalMillis(2027, 1, 1, 16, 0));
    CHECK(once.id != hourly.id);

    // The next run is on time again: no note.
    h.clock.Set(LocalMillis(2027, 1, 1, 16, 0));
    h.scheduler->RunDue();
    REQUIRE(h.target.fired().size() == 3);
    CHECK(h.target.fired().back().content == "hourly");
    CHECK_FALSE(h.target.fired().back().meta.contains("due"));
}

TEST_CASE("a fire names its due minute only once it is late", "[scheduler][catchup]") {
    // The chat shows the frame's attributes: a due minute on every fire said
    // "due now" on the on-time ones. It comes with the late note, and only
    // with it.
    const auto fire_after = [](std::chrono::milliseconds delay) {
        Harness h(LocalMillis(2027, 1, 1, 10, 0));
        const auto due = LocalMillis(2027, 1, 1, 10, 30);
        MustAdd(h.scheduler->AddOnce("s1", due, "x"));
        h.clock.Set(due + delay.count());
        h.scheduler->RunDue();
        REQUIRE(h.target.fired().size() == 1);
        return h.target.fired()[0];
    };
    const auto just_in_time = fire_after(kLateAfter - 1ms);
    CHECK_FALSE(just_in_time.meta.contains("due"));
    CHECK(just_in_time.content == "x");
    const auto late = fire_after(kLateAfter);
    CHECK(late.meta.at("due") == "2027-01-01 10:30");
    CHECK(late.meta.at("schedule") == "sch-1");
    CHECK_THAT(late.content, ContainsSubstring("it was due at 2027-01-01 10:30."));
}

TEST_CASE("a slow fire makes a later one in the same pass late, measured when it fires",
          "[scheduler][catchup][regression]") {
    // The pass read the clock once: a fire after a slow one (a session
    // reopened) was reported on time.
    Harness h(LocalMillis(2027, 1, 1, 10, 0));
    const auto due = LocalMillis(2027, 1, 1, 10, 30);
    MustAdd(h.scheduler->AddOnce("s1", due, "first"));
    MustAdd(h.scheduler->AddOnce("s2", due, "second"));
    h.clock.Set(due);
    bool slowed = false;
    h.target.during = [&] {
        if (!slowed) h.clock.Advance(std::chrono::minutes(10));
        slowed = true;
    };
    h.scheduler->RunDue();
    const auto fired = h.target.fired();
    REQUIRE(fired.size() == 2);
    CHECK(fired[0].content == "first");
    CHECK_THAT(fired[1].content, ContainsSubstring("it was due at 2027-01-01 10:30."));
}

TEST_CASE("a slow fire that asks for a retry waits the retry delay from when it returned",
          "[scheduler][regression]") {
    // The retry deadline was measured from before the fire: a fire slower
    // than the delay was retried at once.
    Harness h(LocalMillis(2027, 1, 1, 10, 0));
    const auto due = LocalMillis(2027, 1, 1, 10, 30);
    MustAdd(h.scheduler->AddOnce("s1", due, "x"));
    h.clock.Set(due);
    h.target.outcome = {FireOutcome::kRetry, "busy"};
    h.target.during = [&] { h.clock.Advance(std::chrono::minutes(1)); };
    const auto wait = h.scheduler->RunDue();
    REQUIRE(wait.has_value());
    CHECK(*wait == std::chrono::duration_cast<std::chrono::milliseconds>(kRetryDelay).count());
}

TEST_CASE("a slow late fire goes on from when it started, skipping no run it did not count",
          "[scheduler][catchup][regression]") {
    // Hourly, due 11:00, fired at 12:20 (the note counts 12:00 as missed),
    // returning at 13:05: the next run is 13:00, not 14:00 -- measured from
    // the return, 13:00 was neither delivered nor counted.
    Harness h(LocalMillis(2027, 1, 1, 10, 30));
    MustAdd(h.scheduler->AddRecurring("s1", "0 * * * *", "hourly"));
    h.clock.Set(LocalMillis(2027, 1, 1, 12, 20));
    h.target.during = [&] { h.clock.Advance(std::chrono::minutes(45)); };
    h.scheduler->RunDue();
    REQUIRE(h.target.fired().size() == 1);
    CHECK_THAT(h.target.fired()[0].content, ContainsSubstring("1 later run was missed"));
    const auto listed = h.scheduler->List();
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].due_ms == LocalMillis(2027, 1, 1, 13, 0));
}

TEST_CASE("the missed-run count stops at its cap, and says so past it", "[scheduler][catchup]") {
    const auto late_by = [](int minutes) {
        Harness h(LocalMillis(2027, 1, 1, 10, 0) + 30'000);
        MustAdd(h.scheduler->AddRecurring("s1", "* * * * *", "x"));  // due 10:01
        h.clock.Set(LocalMillis(2027, 1, 1, 10, 1) + std::int64_t{minutes} * 60'000);
        h.scheduler->RunDue();
        REQUIRE(h.target.fired().size() == 1);
        return h.target.fired()[0].content;
    };
    static_assert(kMaxMissedCounted == 1000);
    CHECK_THAT(late_by(kMaxMissedCounted), ContainsSubstring("1000 later runs were missed"));
    CHECK_THAT(late_by(kMaxMissedCounted + 1), ContainsSubstring("More than 1000 later runs"));
}

TEST_CASE("schedules and their ids survive a restart", "[scheduler]") {
    Harness h;
    const auto a = MustAdd(h.scheduler->AddOnce("s1", h.clock.NowMillis() + 60'000, "a"));
    const auto b = MustAdd(h.scheduler->AddRecurring("s1", "@daily", "b"));
    CHECK(h.scheduler->Cancel(a.id, nullptr) == Scheduler::Cancelled::kCancelled);
    h.Rebuild();
    const auto left = h.scheduler->List();
    REQUIRE(left.size() == 1);
    CHECK(left[0].id == b.id);
    CHECK(left[0].cron == "@daily");
    CHECK(left[0].prompt == "b");
    // An id is never reused, even one cancelled before the restart.
    CHECK(MustAdd(h.scheduler->AddRecurring("s1", "@daily", "c")).id == "sch-3");
}

TEST_CASE("a lost id counter never makes a new schedule overwrite a stored one",
          "[scheduler]") {
    Harness h;
    MustAdd(h.scheduler->AddRecurring("s1", "@daily", "a"));
    const auto kept = MustAdd(h.scheduler->AddRecurring("s1", "@hourly", "b"));
    // The counter row goes (an older store, a failed write): ids come from
    // the stored ones.
    h.storage.Delete("scheduler", "next_id");
    h.Rebuild();
    const auto fresh = MustAdd(h.scheduler->AddRecurring("s1", "@weekly", "c"));
    CHECK(fresh.id == "sch-3");
    CHECK(h.scheduler->List().size() == 3);
    h.Rebuild();
    const auto all = h.scheduler->ListFor("s1");
    REQUIRE(all.size() == 3);
    CHECK(std::any_of(all.begin(), all.end(), [&](const Schedule& one) {
        return one.id == kept.id && one.prompt == "b";
    }));
}

TEST_CASE("the bounds: per session, overall, the prompt, and the time", "[scheduler][bounds]") {
    Harness h;
    const auto in_a_minute = h.clock.NowMillis() + 60'000;
    for (std::size_t i = 0; i < kMaxSchedulesPerSession; ++i) {
        MustAdd(h.scheduler->AddOnce("s1", in_a_minute, "x"));
    }
    auto refused = h.scheduler->AddOnce("s1", in_a_minute, "one too many");
    CHECK_FALSE(refused.schedule.has_value());
    CHECK_THAT(refused.error, ContainsSubstring("this session already has"));
    // Another session is not held to this one's count ...
    MustAdd(h.scheduler->AddOnce("s2", in_a_minute, "x"));
    // ... but every session is to the server's.
    std::size_t total = h.scheduler->List().size();
    for (int session = 3; total < kMaxSchedules; ++session) {
        for (std::size_t i = 0; i < kMaxSchedulesPerSession && total < kMaxSchedules; ++i, ++total) {
            std::string id = "s";
            id.append(std::to_string(session));
            MustAdd(h.scheduler->AddOnce(id, in_a_minute, "x"));
        }
    }
    refused = h.scheduler->AddOnce("s-new", in_a_minute, "x");
    CHECK_FALSE(refused.schedule.has_value());
    CHECK_THAT(refused.error, ContainsSubstring("the most it keeps"));

    Harness fresh;
    const auto now = fresh.clock.NowMillis();
    CHECK_THAT(fresh.scheduler->AddOnce("s1", now, "x").error,
               ContainsSubstring("not in the future"));
    CHECK_THAT(fresh.scheduler->AddOnce("s1", now + 400LL * 24 * 3600 * 1000, "x").error,
               ContainsSubstring("more than a year away"));
    CHECK_THAT(fresh.scheduler->AddOnce("s1", now + 60'000, "").error,
               ContainsSubstring("empty"));
    CHECK_THAT(fresh.scheduler->AddOnce("s1", now + 60'000, std::string(kMaxPromptBytes + 1, 'x'))
                   .error,
               ContainsSubstring("longer than"));
    CHECK_THAT(fresh.scheduler->AddRecurring("s1", "61 * * * *", "x").error,
               ContainsSubstring("outside 0-59"));
    CHECK(fresh.scheduler->List().empty());
}

TEST_CASE("a fire's outcome: gone drops the session's schedules, retry is bounded, lost skips",
          "[scheduler]") {
    SECTION("gone") {
        Harness h;
        const auto due = h.clock.NowMillis() + 60'000;
        MustAdd(h.scheduler->AddOnce("s1", due, "a"));
        MustAdd(h.scheduler->AddRecurring("s1", "@daily", "b"));
        MustAdd(h.scheduler->AddOnce("s2", due + 60'000, "c"));
        h.target.outcome = {FireOutcome::kGone, "deleted"};
        h.clock.Set(due);
        h.scheduler->RunDue();
        const auto left = h.scheduler->List();
        REQUIRE(left.size() == 1);
        CHECK(left[0].session_id == "s2");
    }
    SECTION("retry, then give the run up") {
        Harness h;
        const auto due = h.clock.NowMillis() + 60'000;
        MustAdd(h.scheduler->AddOnce("s1", due, "a"));
        h.target.outcome = {FireOutcome::kRetry, "not yet"};
        h.clock.Set(due);
        h.scheduler->RunDue();
        CHECK(h.target.fired().size() == 1);
        // Waiting out the retry: not again before it.
        h.scheduler->RunDue();
        CHECK(h.target.fired().size() == 1);
        for (int i = 1; i < kMaxFireAttempts; ++i) {
            h.clock.Advance(kRetryDelay);
            h.scheduler->RunDue();
        }
        CHECK(h.target.fired().size() == static_cast<std::size_t>(kMaxFireAttempts));
        CHECK(h.scheduler->List().empty());  // given up: nothing holds the server for it
    }
    SECTION("retry that then delivers") {
        Harness h;
        const auto due = h.clock.NowMillis() + 60'000;
        MustAdd(h.scheduler->AddOnce("s1", due, "a"));
        h.target.outcome = {FireOutcome::kRetry, "not yet"};
        h.clock.Set(due);
        h.scheduler->RunDue();
        h.target.outcome = {FireOutcome::kDelivered, ""};
        h.clock.Advance(kRetryDelay);
        h.scheduler->RunDue();
        CHECK(h.target.fired().size() == 2);
        CHECK(h.scheduler->List().empty());
    }
    SECTION("lost") {
        Harness h(LocalMillis(2027, 1, 1, 10, 0));
        MustAdd(h.scheduler->AddRecurring("s1", "0 * * * *", "a"));
        h.target.outcome = {FireOutcome::kLost, "its preset is gone"};
        h.clock.Set(LocalMillis(2027, 1, 1, 11, 0));
        h.scheduler->RunDue();
        const auto left = h.scheduler->List();
        REQUIRE(left.size() == 1);
        CHECK(left[0].due_ms == LocalMillis(2027, 1, 1, 12, 0));
    }
    SECTION("cancelled while it fires: not put back") {
        Harness h(LocalMillis(2027, 1, 1, 10, 0));
        const auto every = MustAdd(h.scheduler->AddRecurring("s1", "0 * * * *", "a"));
        h.target.during = [&] { (void)h.scheduler->Cancel(every.id, nullptr); };
        h.clock.Set(LocalMillis(2027, 1, 1, 11, 0));
        h.scheduler->RunDue();
        CHECK(h.scheduler->List().empty());
    }
}

TEST_CASE("a session cancels only its own schedules; the person any", "[scheduler]") {
    Harness h;
    const auto mine = MustAdd(h.scheduler->AddRecurring("s1", "@daily", "a"));
    const std::string me = "s1";
    const std::string other = "s2";
    CHECK(h.scheduler->Cancel(mine.id, &other) == Scheduler::Cancelled::kNotThisSession);
    CHECK(h.scheduler->Cancel("sch-99", &me) == Scheduler::Cancelled::kUnknown);
    CHECK(h.scheduler->List().size() == 1);
    CHECK(h.scheduler->Cancel(mine.id, &me) == Scheduler::Cancelled::kCancelled);
    CHECK(h.scheduler->Cancel(mine.id, nullptr) == Scheduler::Cancelled::kUnknown);
}

TEST_CASE("the person's cancel tells the session that set it; a model's own cancel does not",
          "[scheduler]") {
    Harness h;
    const auto first = MustAdd(h.scheduler->AddRecurring("s1", "@daily", "check the build\nthen"));
    const auto second = MustAdd(h.scheduler->AddRecurring("s1", "@hourly", "b"));
    const std::string me = "s1";

    // The model cancels its own: it knows, and nothing is sent.
    CHECK(h.scheduler->Cancel(second.id, &me) == Scheduler::Cancelled::kCancelled);
    CHECK(h.target.notices().empty());

    // The person's cancel: one notice, to the session that set it.
    CHECK(h.scheduler->Cancel(first.id, nullptr) == Scheduler::Cancelled::kCancelled);
    auto notices = h.target.notices();
    REQUIRE(notices.size() == 1);
    CHECK(notices[0].session_id == "s1");
    CHECK(notices[0].content ==
          "The user cancelled scheduled prompt sch-1 (\"check the build ...\"): it will not run "
          "again.");
    CHECK(notices[0].meta == std::map<std::string, std::string>{{"schedule", "sch-1"}});

    // Nothing cancelled, nothing told.
    CHECK(h.scheduler->Cancel(first.id, nullptr) == Scheduler::Cancelled::kUnknown);
    CHECK(h.target.notices().size() == 1);

    // A notice that cannot be delivered (the session is not live) leaves the
    // cancel done.
    const auto third = MustAdd(h.scheduler->AddOnce("s2", h.clock.NowMillis() + 60'000, "c"));
    h.target.notice_outcome = {FireOutcome::kLost, "not live"};
    CHECK(h.scheduler->Cancel(third.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(h.target.notices().size() == 2);
    CHECK(h.scheduler->List().empty());
    CHECK(h.target.fired().empty());

    // ... and so does one that throws.
    const auto fourth = MustAdd(h.scheduler->AddOnce("s2", h.clock.NowMillis() + 60'000, "d"));
    h.target.notice_throws = true;
    CHECK(h.scheduler->Cancel(fourth.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(h.target.notices().size() == 3);
    CHECK(h.scheduler->List().empty());
}

TEST_CASE("the person's cancel of a schedule being fired is told after that fire",
          "[scheduler]") {
    // The fire is under way: its prompt may still land, so the notice that
    // says "no more" comes after it -- into the session the fire may have
    // reopened -- and the schedule does not run again.
    Harness h;
    const auto every = MustAdd(h.scheduler->AddRecurring("s1", "@hourly", "check"));
    std::size_t notices_during_fire = 99;
    h.target.during = [&] {
        CHECK(h.scheduler->Cancel(every.id, nullptr) == Scheduler::Cancelled::kCancelled);
        notices_during_fire = h.target.notices().size();
    };
    h.clock.Set(LocalMillis(2027, 1, 1, 11, 0));
    h.scheduler->RunDue();
    CHECK(notices_during_fire == 0);
    REQUIRE(h.target.fired().size() == 1);
    const auto notices = h.target.notices();
    REQUIRE(notices.size() == 1);
    CHECK(notices[0].session_id == "s1");
    CHECK(notices[0].meta == std::map<std::string, std::string>{{"schedule", every.id}});
    CHECK(h.scheduler->List().empty());
    h.target.during = nullptr;
    h.clock.Set(LocalMillis(2027, 1, 1, 12, 0));
    h.scheduler->RunDue();
    CHECK(h.target.fired().size() == 1);
    CHECK(h.target.notices().size() == 1);
}

TEST_CASE("a deleted session's schedules are dropped", "[scheduler]") {
    Harness h;
    MustAdd(h.scheduler->AddRecurring("s1", "@daily", "a"));
    MustAdd(h.scheduler->AddRecurring("s1", "@hourly", "b"));
    MustAdd(h.scheduler->AddRecurring("s2", "@daily", "c"));
    CHECK(h.scheduler->DropSession("s1") == 2);
    CHECK(h.scheduler->List().size() == 1);
    h.Rebuild();  // and from the store
    CHECK(h.scheduler->List().size() == 1);
}

TEST_CASE("the timer thread fires what is due and stops when asked", "[scheduler]") {
    Harness h;
    h.Rebuild(/*timer_thread=*/true);
    const auto due = h.clock.NowMillis() + 60'000;
    MustAdd(h.scheduler->AddOnce("s1", due, "a"));
    h.clock.Set(due);
    // A change wakes the timer, which then finds the first schedule due.
    MustAdd(h.scheduler->AddRecurring("s1", "@yearly", "b"));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (h.target.fired().empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    h.scheduler->Stop();
    REQUIRE(h.target.fired().size() == 1);
    CHECK(h.target.fired()[0].content == "a");
}

// --- tools ----------------------------------------------------------------------

namespace {

struct ToolHarness {
    Harness h;
    std::vector<std::unique_ptr<tools::Tool>> tools =
        MakeScheduleTools(*h.scheduler, h.clock, "");

    tools::Tool& Find(const std::string& name) {
        for (auto& tool : tools) {
            if (tool->spec().name == name) return *tool;
        }
        FAIL("no tool " << name);
        throw std::logic_error("unreachable");
    }

    tools::ToolResult Call(const std::string& name, const nlohmann::json& input,
                           const std::string& session = "s1") {
        tools::ToolContext ctx(common::DefaultLogger());
        ctx.session_id = session;
        return Find(name).execute(input, ctx);
    }
};

}  // namespace

TEST_CASE("the tools schedule, list and cancel this session's prompts", "[scheduler][tools]") {
    ToolHarness t;
    auto result = t.Call("schedule_prompt_after", {{"delay_minutes", 30}, {"prompt", "check CI"}});
    INFO(result.content_text);
    CHECK_FALSE(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("Scheduled sch-1: at 2027-01-01 10:30, once"));
    CHECK_THAT(result.content_text, ContainsSubstring("now 2027-01-01 10:00"));

    result = t.Call("schedule_prompt_at", {{"time", "2027-01-02 09:00"}, {"prompt", "standup"}});
    CHECK_FALSE(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("sch-2: at 2027-01-02 09:00, once"));

    result = t.Call("schedule_recurring_prompt", {{"cron", "0 9 * * 1-5"}, {"prompt", "triage"}});
    CHECK_FALSE(result.is_error);
    CHECK_THAT(result.content_text,
               ContainsSubstring("sch-3: next 2027-01-04 09:00, cron \"0 9 * * 1-5\""));

    // Another session's schedule is not this one's to see or cancel.
    CHECK_FALSE(t.Call("schedule_prompt_after", {{"delay_minutes", 5}, {"prompt", "theirs"}}, "s2")
                    .is_error);
    result = t.Call("list_schedules", nlohmann::json::object());
    CHECK_FALSE(result.is_error);
    CHECK_THAT(result.content_text, ContainsSubstring("Now 2027-01-01 10:00 (local time)."));
    CHECK_THAT(result.content_text, ContainsSubstring("sch-1  at 2027-01-01 10:30, once  check CI"));
    CHECK_THAT(result.content_text, ContainsSubstring("sch-3  next 2027-01-04 09:00"));
    CHECK_THAT(result.content_text, !ContainsSubstring("sch-4"));
    CHECK(t.Call("cancel_schedule", {{"schedule_id", "sch-4"}}).is_error);
    CHECK(t.Call("cancel_schedule", {{"schedule_id", "sch-9"}}).is_error);
    result = t.Call("cancel_schedule", {{"schedule_id", "sch-1"}});
    CHECK_FALSE(result.is_error);
    CHECK(result.content_text == "Cancelled sch-1.");
    CHECK(t.h.scheduler->ListFor("s1").size() == 2);
    CHECK(t.h.scheduler->ListFor("s2").size() == 1);

    result = t.Call("list_schedules", nlohmann::json::object(), "s3");
    CHECK_THAT(result.content_text, ContainsSubstring("This session has no scheduled prompts."));
}

TEST_CASE("the tools refuse what they cannot schedule, saying why", "[scheduler][tools]") {
    ToolHarness t;
    const auto error = [&](const std::string& tool, const nlohmann::json& input) {
        const auto result = t.Call(tool, input);
        CHECK(result.is_error);
        return result.content_text;
    };
    CHECK_THAT(error("schedule_prompt_after", {{"delay_minutes", 0}, {"prompt", "x"}}),
               ContainsSubstring("delay_minutes is 1 to"));
    // The refusal echoes the value, and a time refusal the local time now:
    // the model corrects it without another call.
    CHECK_THAT(error("schedule_prompt_after", {{"delay_minutes", 0}, {"prompt", "x"}}),
               ContainsSubstring("(a year), not 0"));
    CHECK_THAT(error("schedule_prompt_after", {{"delay_minutes", "ten"}, {"prompt", "x"}}),
               ContainsSubstring("delay_minutes"));
    CHECK_THAT(error("schedule_prompt_after", {{"delay_minutes", 5}}), ContainsSubstring("prompt"));
    CHECK_THAT(error("schedule_prompt_at", {{"time", "tomorrow 9am"}, {"prompt", "x"}}),
               ContainsSubstring("YYYY-MM-DD HH:MM"));
    CHECK_THAT(error("schedule_prompt_at", {{"time", "2026-12-31 09:00"}, {"prompt", "x"}}),
               ContainsSubstring("not in the future (local time now 2027-01-01 10:00)"));
    CHECK_THAT(error("schedule_recurring_prompt", {{"cron", "every day"}, {"prompt", "x"}}),
               ContainsSubstring("5 fields"));
    CHECK_THAT(error("cancel_schedule", nlohmann::json::object()), ContainsSubstring("schedule_id"));
    CHECK(t.h.scheduler->List().empty());

    Harness h;
    auto unavailable = MakeScheduleTools(*h.scheduler, h.clock, "scheduling is not available here");
    tools::ToolContext ctx(common::DefaultLogger());
    ctx.session_id = "s1";
    for (auto& tool : unavailable) {
        const auto result = tool->execute({{"delay_minutes", 5}, {"prompt", "x"}}, ctx);
        CHECK(result.is_error);
        CHECK(result.content_text == "scheduling is not available here");
    }
}

TEST_CASE("the tool descriptions name no config, and every field is required",
          "[scheduler][tools]") {
    ToolHarness t;
    for (const auto& tool : t.tools) {
        const auto& definition = tool->spec().definition;
        const std::string text = definition.description + definition.input_schema.dump();
        INFO(tool->spec().name);
        for (const char* config : {"plugins.d", ".json", "settings", "plugin", "policy"}) {
            CHECK_THAT(text, !ContainsSubstring(config));
        }
        const auto& properties = definition.input_schema.at("properties");
        const auto& required = definition.input_schema.value("required", nlohmann::json::array());
        CHECK(required.size() == properties.size());
        CHECK(definition.input_schema.at("additionalProperties") == false);
    }
}

TEST_CASE("a schedule's permission prompt names when, and the prompt", "[scheduler][tools]") {
    ToolHarness t;
    tools::ToolContext ctx(common::DefaultLogger());
    const auto disclosure = t.Find("schedule_prompt_after")
                                .Disclose({{"delay_minutes", 10}, {"prompt", "rm the cache\nnow"}},
                                          ctx);
    CHECK(disclosure.summary == "schedule a prompt (in 10 min): rm the cache now");
    CHECK(disclosure.preview == "rm the cache\nnow");
}

// --- commands -------------------------------------------------------------------

TEST_CASE("/schedules lists every session's schedules; /unschedule cancels any",
          "[scheduler][commands]") {
    Harness h;
    testing::CommandFixture fixture;  // its session is "s1"
    for (auto& command : MakeScheduleCommands(*h.scheduler, h.clock)) {
        fixture.registry.Register(std::move(command));
    }
    auto result = fixture.Run("schedules");
    CHECK(result.status == commands::CommandResult::Status::kOk);
    CHECK(result.message == "no scheduled prompts (now 2027-01-01 10:00)");

    MustAdd(h.scheduler->AddOnce("s1", h.clock.NowMillis() + 60'000, "mine\nsecond line"));
    MustAdd(h.scheduler->AddRecurring("s9", "@daily", "theirs"));
    result = fixture.Run("schedules");
    CHECK_THAT(result.message, ContainsSubstring("2 scheduled prompts (now 2027-01-01 10:00"));
    CHECK_THAT(result.message,
               ContainsSubstring("sch-1  at 2027-01-01 10:01, once  session (this one)  mine ..."));
    CHECK_THAT(result.message,
               ContainsSubstring("sch-2  next 2027-01-02 00:00, cron \"@daily\"  session s9  theirs"));

    // The person's command reaches any session's schedule, and tells the
    // session that set it.
    result = fixture.Run("unschedule", {"sch-2"});
    CHECK(result.status == commands::CommandResult::Status::kOk);
    CHECK(result.message == "cancelled sch-2");
    const auto notices = h.target.notices();
    REQUIRE(notices.size() == 1);
    CHECK(notices[0].session_id == "s9");
    CHECK_THAT(notices[0].content, ContainsSubstring("cancelled scheduled prompt sch-2"));
    result = fixture.Run("unschedule", {"sch-2"});
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK_THAT(result.message, ContainsSubstring("no schedule sch-2"));
    result = fixture.Run("unschedule");
    CHECK(result.status == commands::CommandResult::Status::kError);
    CHECK_THAT(result.message, ContainsSubstring("usage: /unschedule <id>"));
    CHECK(h.scheduler->List().size() == 1);
}

// --- permissions ----------------------------------------------------------------

TEST_CASE("every scheduler tool is allowed by default", "[scheduler][permissions]") {
    const auto spec = MakePermissionSpec();
    std::vector<std::string> names;
    for (const auto& rule : spec.tools) {
        names.push_back(rule.tool);
        CHECK(rule.mode == tools::PermissionMode::AlwaysAllow);
    }
    std::sort(names.begin(), names.end());
    CHECK(names == std::vector<std::string>{"cancel_schedule", "list_schedules",
                                            "schedule_prompt_after", "schedule_prompt_at",
                                            "schedule_recurring_prompt"});
    // And the spec names every tool the plugin registers.
    ToolHarness t;
    for (const auto& tool : t.tools) {
        CHECK(std::find(names.begin(), names.end(), tool->spec().name) != names.end());
    }
}

// --- delivery into real sessions --------------------------------------------------

namespace {

// Answers every request with "done", and records each request's text.
class AnsweringProvider final : public testing::FakeLlmProvider {
public:
    llm::ChatResponse StreamComplete(const llm::ChatRequest& request,
                                     const llm::StreamEventSink& sink) override {
        PushResponse(testing::TextResponse("done"));
        return FakeLlmProvider::StreamComplete(request, sink);
    }
};

// A registry over a real store, with the signal router, the support service
// wired for reopening, and the scheduler's channel registered: what a server
// hands the plugin.
struct DeliveryFixture {
    struct Layout {
        explicit Layout(const std::filesystem::path& base) {
            std::filesystem::create_directories(base / "agents");
            std::filesystem::create_directories(base / "project");
        }
    };
    testing::TempDir dir;
    Layout layout{dir.path()};
    tools::ToolRegistry tools;
    llm::ProviderFactoryRegistry providers;
    agent::SignalRouter router;
    std::unique_ptr<agent::AgentPresetRegistry> presets;
    std::unique_ptr<agent::SessionObserverRegistry> observers;
    std::unique_ptr<session::SessionDatabase> db;
    config::SettingsConfig settings;
    std::unique_ptr<agent::SessionRegistry> registry;
    agent::SessionSupport support{common::DefaultLogger()};
    plugins::ServiceRegistry services;
    std::unique_ptr<SessionFireTarget> target;

    DeliveryFixture() {
        Write("providers.json",
              nlohmann::json{{"providers",
                              {{"main",
                                {{"backend", "fake"},
                                 {"url", "http://localhost:8080/v1"},
                                 {"models", {{"test-model", nlohmann::json::object()}}}}}}}}
                  .dump());
        Write("settings.json", R"({"default_model": "main/test-model"})");
        Write("agents/build.md",
              "---\nname: build\nmodel: main/test-model\n---\nYou are a build agent.\n");
        settings = config::LoadSettingsConfig(dir.path() / "settings.json");
        presets = std::make_unique<agent::AgentPresetRegistry>(dir.path(), settings);
        providers.Register("fake", [](const llm::ProviderConfig&) {
            return std::make_unique<AnsweringProvider>();
        });
        observers = std::make_unique<agent::SessionObserverRegistry>(common::DefaultLogger());
        db = std::make_unique<session::SessionDatabase>(dir.path() / "sessions.db");
        agent::SessionRegistry::Options options;
        options.signal_router = &router;
        registry = std::make_unique<agent::SessionRegistry>(
            *presets, rpc::FinishSessionWiring,
            plugins::HostRegistries{
                .tools = &tools, .providers = &providers, .observers = observers.get()},
            *db, agent::LoopConfig{}, common::DefaultLogger(), options);
        support.Wire(*registry, *db, *presets,
                     agent::SessionSupportLaunch{.settings = &settings, .signal_router = &router});
        services.Provide(agent::kSignalServiceName, &router);
        services.Provide(agent::kSessionSupportServiceName, &support);
        std::string error;
        agent::ExternalChannel channel;
        channel.name = kChannel;
        channel.signals = {kSignal, kCancelSignal};
        REQUIRE(router.RegisterExternalChannel(channel, nullptr, error));
        target = std::make_unique<SessionFireTarget>(&services, true);
    }

    ~DeliveryFixture() {
        if (registry) registry->TerminateAll();
    }

    void Write(const std::filesystem::path& relative, const std::string& contents) const {
        const auto path = dir.path() / relative;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << contents;
    }

    // A session started as a client starts one: a row and a live session.
    std::string Launch() {
        agent::LaunchContext context{*registry, *db, settings, common::DefaultLogger(),
                                     nullptr,   &router};
        agent::LaunchRequest request;
        request.agent_preset = "build";
        request.project_root = (dir.path() / "project").string();
        return agent::Launch(context, request).session_id;
    }

    bool TranscriptHas(const std::string& session_id, const std::string& needle,
                       std::chrono::milliseconds timeout = 10s) const {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            for (const auto& stored : db->LoadMessages(session_id)) {
                for (const auto& block : stored.message.content) {
                    const auto* text = std::get_if<llm::TextBlock>(&block);
                    if (text != nullptr && text->text.find(needle) != std::string::npos) return true;
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(5ms);
        }
    }
};

}  // namespace

TEST_CASE("ReopenSession: a live session stays, a stored one reopens, an unknown one is gone",
          "[session_support][scheduler]") {
    DeliveryFixture f;
    const std::string id = f.Launch();
    const auto live = f.registry->Find(id);
    REQUIRE(live != nullptr);
    CHECK(f.support.ReopenSession(id).outcome == agent::SessionReopenOutcome::kOpen);
    CHECK(f.registry->Find(id) == live);  // left as it is

    f.registry->Terminate(id);
    CHECK(f.support.ReopenSession(id).outcome == agent::SessionReopenOutcome::kOpen);
    const auto reopened = f.registry->Find(id);
    REQUIRE(reopened != nullptr);
    CHECK(reopened != live);
    CHECK(reopened->info().agent_preset == "build");

    const auto unknown = f.support.ReopenSession("01NOSUCHSESSION0000000000");
    CHECK(unknown.outcome == agent::SessionReopenOutcome::kGone);
    CHECK_FALSE(unknown.detail.empty());

    // Not wired (a host that has not started serving): ask again later.
    agent::SessionSupport unwired(common::DefaultLogger());
    CHECK(unwired.ReopenSession(id).outcome == agent::SessionReopenOutcome::kUnavailable);
}

TEST_CASE("a fire lands in its live session as a scheduler signal, and wakes it",
          "[scheduler][delivery]") {
    DeliveryFixture f;
    const std::string id = f.Launch();
    const std::string other = f.Launch();
    const auto result =
        f.target->Fire(id, "check the build", {{"schedule", "sch-1"}, {"due", "2027-01-01 10:30"}});
    INFO(result.detail);
    CHECK(result.outcome == FireOutcome::kDelivered);
    CHECK(f.TranscriptHas(
        id, "<signal source=\"scheduler\" signal=\"prompt\" due=\"2027-01-01 10:30\" "
            "schedule=\"sch-1\">\ncheck the build\n</signal>"));
    // The idle session woke for it: the model answered.
    CHECK(f.TranscriptHas(id, "done"));
    // Addressed: the other session heard nothing.
    CHECK(f.db->LoadMessages(other).empty());
}

TEST_CASE("a fire into a reaped session reopens it from the store", "[scheduler][delivery]") {
    DeliveryFixture f;
    const std::string id = f.Launch();
    f.registry->Terminate(id);  // what the reaper does to a detached, idle session
    REQUIRE(f.registry->Find(id) == nullptr);

    const auto result = f.target->Fire(id, "wake up", {{"schedule", "sch-2"}});
    INFO(result.detail);
    CHECK(result.outcome == FireOutcome::kDelivered);
    const auto reopened = f.registry->Find(id);
    REQUIRE(reopened != nullptr);
    CHECK_FALSE(reopened->ever_attached());  // nobody's: the attach guard's to collect
    CHECK(f.TranscriptHas(id, "wake up"));
    CHECK(f.TranscriptHas(id, "done"));
}

namespace {

// A scheduler firing through the delivery fixture's real target, on a test
// clock: what the plugin runs, minus its timer thread.
struct FiringScheduler {
    explicit FiringScheduler(FireTarget& target)
        : scheduler(Scheduler::Deps{store, target, clock, &pending, common::DefaultLogger(),
                                    false}) {
        scheduler.Start();
    }
    // Sets one prompt due a minute from now and fires it.
    void FireOnce(const std::string& session_id, const std::string& prompt) {
        const auto due = clock.NowMillis() + 60'000;
        MustAdd(scheduler.AddOnce(session_id, due, prompt));
        clock.Set(due);
        scheduler.RunDue();
    }
    testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugins.db"};
    ScheduleStore store{&storage};
    ManualClock clock{LocalMillis(2027, 1, 1, 10, 0)};
    lifetime::PendingTasks pending;
    Scheduler scheduler;
};

}  // namespace

TEST_CASE("a fire into a paused session is written down, and answered at the resume",
          "[scheduler][delivery][pause]") {
    // The fire used to wait in the session's memory, the schedule already
    // gone, while the paused session let the server exit: the prompt was
    // lost. Now it is in the transcript before the server can go.
    DeliveryFixture f;
    const std::string id = f.Launch();
    const auto live = f.registry->Find(id);
    REQUIRE(live != nullptr);
    live->SetPaused(true);
    REQUIRE(live->WaitForIdleForTesting(5s));

    FiringScheduler timer(*f.target);
    timer.FireOnce(id, "check the nightly build");
    CHECK(timer.scheduler.List().empty());   // delivered, so removed
    CHECK(f.TranscriptHas(id, "check the nightly build"));
    REQUIRE(live->WaitForIdleForTesting(5s));
    CHECK(live->paused());
    CHECK(live->settled());   // nothing in memory: the server may exit
    CHECK_FALSE(f.TranscriptHas(id, "done", 0ms));   // not answered while paused
    CHECK(f.db->GetSession(id)->pause_state == session::PauseState::kPausedWithContinuation);

    SECTION("resumed live") {
        live->SetPaused(false);
        CHECK(f.TranscriptHas(id, "done"));
    }
    SECTION("closed first -- the server exited -- and resumed after the reopen") {
        f.registry->Terminate(id);
        REQUIRE(f.registry->Find(id) == nullptr);
        REQUIRE(f.support.ReopenSession(id).outcome == agent::SessionReopenOutcome::kOpen);
        const auto reopened = f.registry->Find(id);
        REQUIRE(reopened != nullptr);
        CHECK(reopened->paused());
        REQUIRE(reopened->WaitForIdleForTesting(5s));
        CHECK_FALSE(f.TranscriptHas(id, "done", 0ms));
        reopened->SetPaused(false);
        CHECK(f.TranscriptHas(id, "done"));
    }
}

TEST_CASE("a fire into a session closed while paused reopens it paused, and waits for the resume",
          "[scheduler][delivery][pause]") {
    // The schedule came due while the session was closed (the server was
    // down, or the reaper took it): the reopen must not run a turn in a
    // session the person paused.
    DeliveryFixture f;
    const std::string id = f.Launch();
    auto live = f.registry->Find(id);
    REQUIRE(live != nullptr);
    live->SetPaused(true);
    REQUIRE(live->WaitForIdleForTesting(5s));
    live.reset();
    f.registry->Terminate(id);
    REQUIRE(f.registry->Find(id) == nullptr);

    FiringScheduler timer(*f.target);
    timer.FireOnce(id, "reply with the word MANGO");
    CHECK(timer.scheduler.List().empty());
    const auto reopened = f.registry->Find(id);
    REQUIRE(reopened != nullptr);
    CHECK(reopened->paused());
    CHECK(f.TranscriptHas(id, "reply with the word MANGO"));
    REQUIRE(reopened->WaitForIdleForTesting(5s));
    CHECK_FALSE(f.TranscriptHas(id, "done", 0ms));

    reopened->SetPaused(false);
    CHECK(f.TranscriptHas(id, "done"));
}

TEST_CASE("a fire for a deleted session is gone, and the scheduler drops it",
          "[scheduler][delivery]") {
    DeliveryFixture f;
    const std::string id = f.Launch();
    f.registry->Terminate(id);
    REQUIRE(f.db->DeleteSession(id));
    auto result = f.target->Fire(id, "anyone?", {});
    CHECK(result.outcome == FireOutcome::kGone);
    result = f.target->Fire("01NOSUCHSESSION0000000000", "anyone?", {});
    CHECK(result.outcome == FireOutcome::kGone);

    // Through the scheduler: the schedule goes with a log line.
    ManualClock clock(LocalMillis(2027, 1, 1, 10, 0));
    ScheduleStore store(nullptr);
    Scheduler scheduler(Scheduler::Deps{store, *f.target, clock, nullptr, common::DefaultLogger()});
    MustAdd(scheduler.AddOnce(id, clock.NowMillis() + 60'000, "a"));
    MustAdd(scheduler.AddRecurring(id, "@daily", "b"));
    clock.Advance(1min);
    scheduler.RunDue();
    CHECK(scheduler.List().empty());
}

TEST_CASE("the person's cancel reaches the live session that set it as a scheduler signal",
          "[scheduler][delivery]") {
    DeliveryFixture f;
    const std::string id = f.Launch();
    const std::string other = f.Launch();
    ManualClock clock(LocalMillis(2027, 1, 1, 10, 0));
    ScheduleStore store(nullptr);
    Scheduler scheduler(Scheduler::Deps{store, *f.target, clock, nullptr, common::DefaultLogger()});
    const auto added = MustAdd(scheduler.AddRecurring(id, "@daily", "check the build"));
    REQUIRE(added.id == "sch-1");

    // The model's own cancel sends nothing (sch-2 is in no message below).
    const auto own = MustAdd(scheduler.AddRecurring(id, "@hourly", "b"));
    REQUIRE(own.id == "sch-2");
    CHECK(scheduler.Cancel(own.id, &id) == Scheduler::Cancelled::kCancelled);

    CHECK(scheduler.Cancel(added.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(f.TranscriptHas(id,
                          "<signal source=\"scheduler\" signal=\"cancelled\" schedule=\"sch-1\">\n"
                          "The user cancelled scheduled prompt sch-1 (\"check the build\"): it "
                          "will not run again.\n</signal>"));
    // Every signal wakes an idle session: its model has heard it.
    CHECK(f.TranscriptHas(id, "done"));
    CHECK_FALSE(f.TranscriptHas(id, "sch-2", 0ms));
    // Addressed: the other session heard nothing.
    CHECK(f.db->LoadMessages(other).empty());
}

TEST_CASE("the person's cancel does not reopen a reaped session, nor reach a deleted one",
          "[scheduler][delivery]") {
    DeliveryFixture f;
    const std::string reaped = f.Launch();
    const std::string deleted = f.Launch();
    f.registry->Terminate(reaped);  // what the reaper does to a detached, idle session
    f.registry->Terminate(deleted);
    REQUIRE(f.db->DeleteSession(deleted));

    CHECK(f.target->NotifyCancelled(reaped, "cancelled", {{"schedule", "sch-1"}}).outcome ==
          FireOutcome::kLost);
    CHECK(f.registry->Find(reaped) == nullptr);  // not reopened for a notice
    CHECK(f.db->LoadMessages(reaped).empty());
    CHECK(f.target->NotifyCancelled(deleted, "cancelled", {}).outcome == FireOutcome::kLost);
    CHECK(f.registry->Find(deleted) == nullptr);

    // Through the scheduler: the cancel is done all the same.
    ManualClock clock(LocalMillis(2027, 1, 1, 10, 0));
    ScheduleStore store(nullptr);
    Scheduler scheduler(Scheduler::Deps{store, *f.target, clock, nullptr, common::DefaultLogger()});
    const auto added = MustAdd(scheduler.AddRecurring(reaped, "@daily", "a"));
    CHECK(scheduler.Cancel(added.id, nullptr) == Scheduler::Cancelled::kCancelled);
    CHECK(scheduler.List().empty());
    CHECK(f.registry->Find(reaped) == nullptr);
    CHECK(f.db->LoadMessages(reaped).empty());
}

TEST_CASE("a host that cannot reopen yet is asked again later", "[scheduler][delivery]") {
    // Before the server is wired (a catch-up fire at startup), the support
    // service answers unavailable: a retry, never a loss.
    agent::SignalRouter router;
    agent::SessionSupport unwired(common::DefaultLogger());
    plugins::ServiceRegistry services;
    services.Provide(agent::kSignalServiceName, &router);
    services.Provide(agent::kSessionSupportServiceName, &unwired);
    SessionFireTarget target(&services, true);
    CHECK(target.Fire("s1", "x", {}).outcome == FireOutcome::kRetry);
    // Without the channel nothing can be delivered at all.
    SessionFireTarget unregistered(&services, false);
    CHECK(unregistered.Fire("s1", "x", {}).outcome == FireOutcome::kLost);
    CHECK(unregistered.NotifyCancelled("s1", "x", {}).outcome == FireOutcome::kLost);
}

TEST_CASE("a fire into a busy session waits for its next boundary", "[scheduler][delivery]") {
    // A turn parked in a tool: the prompt is staged, and the turn reads it
    // after the tool returns, before its next model round.
    agent::SignalRouter router;
    tools::ToolRegistry tools;
    std::atomic<bool> started{false};
    auto gate = std::make_unique<testing::GatedTool>("gate", started);
    auto* gate_ptr = gate.get();
    tools.Register(std::move(gate));
    agent::SessionObserverRegistry observers(common::DefaultLogger());
    agent::AgentPreset preset;
    preset.name = "test";
    preset.tools = {"gate"};
    preset.run_mode = tools::PermissionRunMode::Normal;
    preset.permission_mode = testing::AllowAllPolicy(tools);
    auto provider = std::make_unique<testing::FakeLlmProvider>();
    auto* provider_ptr = provider.get();
    provider->PushResponse(testing::ToolUseResponse("call-1", "gate"));
    provider->PushResponse(testing::TextResponse("read it"));
    auto store = std::make_unique<testing::InMemoryHistoryStore>();
    agent::SessionParams params;
    params.session_id = "busy";
    params.name = "busy";
    params.agent_preset = "test";
    params.project_root = std::filesystem::temp_directory_path();
    rpc::FinishSessionWiring(params);
    auto session = std::make_shared<agent::Session>(std::move(params), preset, std::move(provider),
                                                    std::move(store), tools, agent::LoopConfig{},
                                                    observers, common::DefaultLogger());
    router.SetSessionLookup([session](const std::string& id) {
        return id == "busy" ? session : std::shared_ptr<agent::Session>();
    });
    std::string error;
    agent::ExternalChannel channel;
    channel.name = kChannel;
    channel.signals = {kSignal};
    REQUIRE(router.RegisterExternalChannel(channel, nullptr, error));
    plugins::ServiceRegistry services;
    services.Provide(agent::kSignalServiceName, &router);
    SessionFireTarget target(&services, true);

    REQUIRE(session->SubmitTurn("start"));
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!started.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    REQUIRE(started.load());
    CHECK(target.Fire("busy", "scheduled while busy", {{"schedule", "sch-7"}}).outcome ==
          FireOutcome::kDelivered);
    gate_ptr->Release();
    CHECK(session->WaitForIdleForTesting(5s));
    session->Terminate();

    // One turn: the tool's round, then the model's next round with the
    // prompt in front of it.
    REQUIRE(provider_ptr->call_count() == 2);
    bool seen = false;
    for (const auto& message : provider_ptr->requests()[1].messages) {
        for (const auto& block : message.content) {
            const auto* text = std::get_if<llm::TextBlock>(&block);
            if (text != nullptr && text->text.find("scheduled while busy") != std::string::npos) {
                seen = true;
            }
        }
    }
    CHECK(seen);
}
