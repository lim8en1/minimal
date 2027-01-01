// cost-tracker's spend by period (spend.hpp): the pure bucketing over an
// injected clock and UTC offset, the aggregation across every stored session,
// and the two surfaces that render it -- the endpoint's "spend" method and
// `/cost by`.

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include "commands_core_fixture.hpp"
#include "cost_command.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "minimal/plugins/plugin_storage.hpp"
#include "minimal/testing/temp_dir.hpp"
#include "spend.hpp"

#include "../plugins/server/cost-tracker/in_flight.hpp"
#include "../plugins/server/cost-tracker/policy.hpp"
#include "../plugins/server/cost-tracker/rpc_service.hpp"
#include "../plugins/server/cost-tracker/session_index.hpp"

using namespace minimal;
using namespace minimal::cost_tracker;
using namespace std::chrono;
using Status = commands::CommandResult::Status;

namespace {

// Unix ms of a UTC civil time.
std::int64_t Utc(int y, unsigned m, unsigned d, int h = 0, int min = 0) {
    const sys_seconds at = sys_days{year{y} / month{m} / day{d}} + hours{h} + minutes{min};
    return duration_cast<milliseconds>(at.time_since_epoch()).count();
}

std::vector<std::string> Labels(const std::vector<SpendBucketBounds>& buckets) {
    std::vector<std::string> labels;
    for (const auto& bucket : buckets) labels.push_back(bucket.label);
    return labels;
}

TurnRecord TurnAt(std::int64_t at, const std::string& model, std::int64_t in, std::int64_t out,
                  bool reported = true) {
    TurnRecord turn;
    turn.model = model;
    turn.at_unix_ms = at;
    turn.usage = UsageRecord{in, out, 0, 0, reported};
    return turn;
}

RateResolver M1Only() {
    // $2/Mtok in, $8/Mtok out for m1; every other model is unpriced.
    return [](const PricedProvider&, const std::string& model) -> std::optional<Rate> {
        if (model != "m1") return std::nullopt;
        Rate rate;
        rate.input_per_mtok = 2.0;
        rate.output_per_mtok = 8.0;
        return rate;
    };
}

struct Harness {
    minimal::testing::TempDir dir;
    plugins::PluginStorage storage{dir.path() / "plugin_storage.db"};
    CostStore store{&storage};
    InFlightUsage in_flight;
    SessionIndex index{store};
    RateTable rates{[] {
                        RateSources sources;
                        sources.config_rates = nlohmann::json::parse(
                            R"({"m1": {"input": 2.0, "output": 8.0}})");
                        return sources;
                    }(),
                    &storage};
};

// A blob as the store wrote it before project_root existed.
void StoreLegacy(Harness& harness) {
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "legacy",
                        R"({"parent_session_id": "", "turns": []})");
}

// Friday 2026-12-18 14:30 UTC.
const std::int64_t kNow = Utc(2026, 12, 18, 14, 30);

SpendClock FixedClock(std::int64_t now, seconds offset = seconds{0}) {
    return SpendClock{[now] { return now; }, FixedUtcOffset(offset)};
}

}  // namespace

TEST_CASE("day buckets end at local midnight, oldest first, the last holding now",
          "[cost_tracker][spend]") {
    const auto buckets = SpendBuckets(SpendPeriod::kDay, 3, kNow, FixedUtcOffset(seconds{0}));
    REQUIRE(buckets.size() == 3);
    CHECK(Labels(buckets) ==
          std::vector<std::string>{"2026-12-16 Wed", "2026-12-17 Thu", "2026-12-18 Fri"});
    CHECK(buckets[0].start_unix_ms == Utc(2026, 12, 16));
    CHECK(buckets[0].end_unix_ms == buckets[1].start_unix_ms);
    CHECK(buckets[2].start_unix_ms == Utc(2026, 12, 18));
    CHECK(buckets[2].end_unix_ms == Utc(2026, 12, 19));
}

TEST_CASE("buckets follow the injected offset: ahead of and behind UTC, half hours too",
          "[cost_tracker][spend]") {
    // +05:30 at 20:00 UTC is 01:30 the next local day.
    const auto ahead = SpendBuckets(SpendPeriod::kDay, 1, Utc(2026, 12, 18, 20),
                                    FixedUtcOffset(hours{5} + minutes{30}));
    CHECK(ahead.front().label == "2026-12-19 Sat");
    CHECK(ahead.front().start_unix_ms == Utc(2026, 12, 18, 18, 30));

    // -08:00 at 03:00 UTC is 19:00 the previous local day.
    const auto behind =
        SpendBuckets(SpendPeriod::kDay, 1, Utc(2026, 12, 18, 3), FixedUtcOffset(hours{-8}));
    CHECK(behind.front().label == "2026-12-17 Thu");
    CHECK(behind.front().start_unix_ms == Utc(2026, 12, 17, 8));
    CHECK(behind.front().end_unix_ms == Utc(2026, 12, 18, 8));

    // Hours start on the LOCAL hour: at +05:30 that is half past in UTC.
    const auto hourly = SpendBuckets(SpendPeriod::kHour, 3, Utc(2026, 12, 18, 10, 45),
                                     FixedUtcOffset(hours{5} + minutes{30}));
    CHECK(Labels(hourly) == std::vector<std::string>{"2026-12-18 14:00", "2026-12-18 15:00",
                                                     "2026-12-18 16:00"});
    CHECK(hourly.front().start_unix_ms == Utc(2026, 12, 18, 8, 30));
    CHECK(hourly.back().end_unix_ms == Utc(2026, 12, 18, 11, 30));
}

TEST_CASE("weeks are ISO weeks: Monday first, numbered by their Thursday's year",
          "[cost_tracker][spend]") {
    const auto utc = FixedUtcOffset(seconds{0});
    // Saturday 2027-01-02 lies in 2026's 53rd week (Monday 2026-12-28).
    const auto weeks = SpendBuckets(SpendPeriod::kWeek, 2, Utc(2027, 1, 2, 12), utc);
    CHECK(Labels(weeks) == std::vector<std::string>{"2026-W52", "2026-W53"});
    CHECK(weeks.back().start_unix_ms == Utc(2026, 12, 28));
    CHECK(weeks.back().end_unix_ms == Utc(2027, 1, 4));

    // Sunday's last minute is still that week; Monday starts the next.
    CHECK(SpendBuckets(SpendPeriod::kWeek, 1, Utc(2027, 1, 3, 23, 59), utc).front().label ==
          "2026-W53");
    CHECK(SpendBuckets(SpendPeriod::kWeek, 1, Utc(2027, 1, 4), utc).front().label == "2027-W01");
    // 2026-01-01 is a Thursday: its week (from Monday 2025-12-29) is 2026-W01.
    const auto first = SpendBuckets(SpendPeriod::kWeek, 1, Utc(2025, 12, 30), utc);
    CHECK(first.front().label == "2026-W01");
    CHECK(first.front().start_unix_ms == Utc(2025, 12, 29));
    CHECK(SpendBuckets(SpendPeriod::kWeek, 1, kNow, utc).front().label == "2026-W51");
}

TEST_CASE("months step on the calendar, across a year and February",
          "[cost_tracker][spend]") {
    const auto months = SpendBuckets(SpendPeriod::kMonth, 4, Utc(2026, 3, 15),
                                     FixedUtcOffset(hours{1}));
    CHECK(Labels(months) == std::vector<std::string>{"2025-12", "2026-01", "2026-02", "2026-03"});
    // Local midnight of the 1st at +01:00 is 23:00 UTC the day before.
    CHECK(months[2].start_unix_ms == Utc(2026, 1, 31, 23));
    CHECK(months[2].end_unix_ms == Utc(2026, 2, 28, 23));
    CHECK(months[3].end_unix_ms == Utc(2026, 3, 31, 23));
}

TEST_CASE("a DST change keeps day buckets on local midnight", "[cost_tracker][spend]") {
    // A synthetic zone: +01:00 until 2026-03-29 01:00 UTC, +02:00 after.
    const std::int64_t change = Utc(2026, 3, 29, 1);
    const UtcOffset zone = [change](sys_seconds at) -> seconds {
        return duration_cast<milliseconds>(at.time_since_epoch()).count() < change ? hours{1}
                                                                                   : hours{2};
    };
    const auto days = SpendBuckets(SpendPeriod::kDay, 3, Utc(2026, 3, 30, 12), zone);
    CHECK(Labels(days) ==
          std::vector<std::string>{"2026-03-28 Sat", "2026-03-29 Sun", "2026-03-30 Mon"});
    CHECK(days[0].start_unix_ms == Utc(2026, 3, 27, 23));
    CHECK(days[1].start_unix_ms == Utc(2026, 3, 28, 23));
    CHECK(days[2].start_unix_ms == Utc(2026, 3, 29, 22));  // the short day: 23 hours
}

TEST_CASE("a DST fall-back that repeats local midnight starts the day at the first one",
          "[cost_tracker][spend]") {
    // +02:00 until 2026-10-25 22:30 UTC, +01:00 after: local midnight of the
    // 26th is read at 22:00 UTC and again at 23:00 UTC. The day starts at
    // the first; the second left the previous day an hour of it.
    const std::int64_t change = Utc(2026, 10, 25, 22, 30);
    const UtcOffset zone = [change](sys_seconds at) -> seconds {
        return duration_cast<milliseconds>(at.time_since_epoch()).count() < change ? hours{2}
                                                                                   : hours{1};
    };
    const auto days = SpendBuckets(SpendPeriod::kDay, 3, Utc(2026, 10, 27, 12), zone);
    CHECK(days[1].start_unix_ms == Utc(2026, 10, 25, 22));
    CHECK(days[0].end_unix_ms == Utc(2026, 10, 25, 22));
    CHECK(days[2].start_unix_ms == Utc(2026, 10, 26, 23));
}

TEST_CASE("a DST fall-back's repeated hour names each pass by its offset",
          "[cost_tracker][spend][regression]") {
    // +02:00 until 2026-10-25 01:00 UTC, +01:00 after: local 02:00 comes
    // twice. Both rows read "02:00" with different totals before.
    const std::int64_t change = Utc(2026, 10, 25, 1);
    const UtcOffset zone = [change](sys_seconds at) -> seconds {
        return duration_cast<milliseconds>(at.time_since_epoch()).count() < change ? hours{2}
                                                                                   : hours{1};
    };
    const auto hourly = SpendBuckets(SpendPeriod::kHour, 3, Utc(2026, 10, 25, 1, 30), zone);
    CHECK(Labels(hourly) == std::vector<std::string>{"2026-10-25 01:00",
                                                     "2026-10-25 02:00 UTC+02:00",
                                                     "2026-10-25 02:00 UTC+01:00"});
}

TEST_CASE("a DST jump that skips local midnight starts the day just past the jump",
          "[cost_tracker][spend]") {
    // A Chile-like zone: -04:00 until 2026-09-06 04:00 UTC, when local
    // midnight jumps to 01:00 (-03:00). The 6th has no 00:00; its bucket
    // starts at the jump, never at 23:00 on the 5th.
    const std::int64_t change = Utc(2026, 9, 6, 4);
    const UtcOffset zone = [change](sys_seconds at) -> seconds {
        return duration_cast<milliseconds>(at.time_since_epoch()).count() < change ? hours{-4}
                                                                                   : hours{-3};
    };
    const auto days = SpendBuckets(SpendPeriod::kDay, 3, Utc(2026, 9, 7, 12), zone);
    CHECK(Labels(days) ==
          std::vector<std::string>{"2026-09-05 Sat", "2026-09-06 Sun", "2026-09-07 Mon"});
    CHECK(days[0].start_unix_ms == Utc(2026, 9, 5, 4));
    CHECK(days[1].start_unix_ms == change);  // 01:00 local: the short day
    CHECK(days[0].end_unix_ms == change);
    CHECK(days[2].start_unix_ms == Utc(2026, 9, 7, 3));
}

TEST_CASE("aggregation fills buckets, keeps empty ones, and never prices the unpriced as zero",
          "[cost_tracker][spend]") {
    const std::vector<TurnRecord> turns = {
        TurnAt(Utc(2026, 12, 16, 9), "m1", 1'000'000, 0),          // $2, oldest bucket
        TurnAt(Utc(2026, 12, 18, 1), "m1", 0, 500'000),            // $4, today
        TurnAt(Utc(2026, 12, 18, 2), "mystery", 10, 10),           // no rate
        TurnAt(Utc(2026, 12, 18, 3), "m1", 0, 0, false),           // unreported usage
        TurnAt(Utc(2026, 12, 13, 23, 59), "m1", 1'000'000, 0),     // before the window
        TurnAt(Utc(2026, 12, 19), "m1", 1'000'000, 0),             // after now's bucket
    };
    const auto report = AggregateSpend(turns, SpendPeriod::kDay, 4, kNow,
                                       FixedUtcOffset(seconds{0}), M1Only());
    REQUIRE(report.buckets.size() == 4);

    const auto& oldest = report.buckets[0].totals;  // 12-15: empty
    CHECK(report.buckets[0].bounds.label == "2026-12-15 Tue");
    CHECK(oldest.total_turns == 0);
    CHECK(oldest.total_cost == 0.0);
    CHECK(oldest.total_cost_known);

    CHECK(report.buckets[1].totals.total_turns == 1);
    CHECK(report.buckets[1].totals.total_cost == 2.0);
    CHECK(report.buckets[2].totals.total_turns == 0);  // 12-17: empty

    const auto& today = report.buckets[3].totals;
    CHECK(today.total_turns == 3);
    CHECK(today.unpriced_turns == 2);
    CHECK_FALSE(today.total_cost_known);
    CHECK(today.total_cost == 4.0);  // the priced share: a floor

    CHECK(report.window.total_turns == 4);
    CHECK(report.window.unpriced_turns == 2);
    CHECK(report.window.total_cost == 6.0);
    CHECK_FALSE(report.window.total_cost_known);

    // The current periods, whatever the requested one.
    REQUIRE(report.current.size() == 4);
    CHECK(report.current[0].first == SpendPeriod::kHour);
    CHECK(report.current[0].second.totals.total_turns == 0);  // nothing at 14:00
    CHECK(report.current[1].second.totals.total_turns == 3);  // today
    CHECK(report.current[2].second.bounds.label == "2026-W51");
    // Monday 12-14 to the next Monday: not the 13th's turn, the 19th's yes.
    CHECK(report.current[2].second.totals.total_turns == 5);
    // The whole of December: the turn stamped after now is in it too.
    CHECK(report.current[3].second.totals.total_turns == 6);
}

TEST_CASE("the report spans every session; a subagent's turns count once",
          "[cost_tracker][spend]") {
    Harness harness;
    harness.store.AppendTurn("root", "", "", TurnAt(Utc(2026, 12, 18, 9), "m1", 1'000'000, 0));
    harness.store.AppendTurn("child", "root", "", TurnAt(Utc(2026, 12, 18, 10), "m1", 500'000, 0));
    harness.store.AppendTurn("other", "", "", TurnAt(Utc(2026, 12, 17, 10), "m1", 500'000, 0));
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "broken", "{nope");

    const auto report =
        BuildSpendReport(harness.store, harness.rates, SpendPeriod::kDay, 2, FixedClock(kNow));
    REQUIRE(report.buckets.size() == 2);
    CHECK(report.buckets[0].totals.total_cost == 1.0);
    CHECK(report.buckets[1].totals.total_turns == 2);
    CHECK(report.buckets[1].totals.total_cost == 3.0);  // root $2 + child $1, no roll-up twice
    CHECK(report.window.total_cost == 4.0);
    CHECK(report.skipped_sessions == 1);
}

TEST_CASE("the stored-session walk hands each held history over once, never a copy of all",
          "[cost_tracker][spend]") {
    // A report over the whole store folds each session's turns as its blob
    // is read: the walk counts what it visited and skipped, like
    // CollectStoredTurns, without collecting the turns.
    Harness harness;
    harness.store.AppendTurn("a", "", "/work/repo", TurnAt(Utc(2026, 12, 18, 9), "m1", 1, 0));
    harness.store.AppendTurn("a", "", "/work/repo", TurnAt(Utc(2026, 12, 18, 10), "m1", 1, 0));
    harness.store.AppendTurn("b", "", "/elsewhere", TurnAt(Utc(2026, 12, 18, 9), "m1", 1, 0));
    harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "broken", "{nope");
    std::vector<std::string> visited;
    std::size_t turns = 0;
    const StoredSessions all = ForEachStoredSession(
        harness.store, nullptr, [&](const std::string& id, const SessionHistory& history) {
            visited.push_back(id);
            turns += history.turns.size();
        });
    CHECK(visited == std::vector<std::string>{"a", "b"});
    CHECK(turns == 3);
    CHECK(all.sessions == 2);
    CHECK(all.skipped_sessions == 1);

    ProjectScope scope("/work/repo", StoredProjects{});
    visited.clear();
    const StoredSessions scoped = ForEachStoredSession(
        harness.store, &scope,
        [&](const std::string& id, const SessionHistory&) { visited.push_back(id); });
    CHECK(visited == std::vector<std::string>{"a"});
    CHECK(scoped.sessions == 1);
    CHECK(scoped.skipped_sessions == 1);
}

TEST_CASE("only a failed read counts as an unreadable session; a scope's failure propagates",
          "[cost_tracker][spend][regression]") {
    // The walk caught everything past the read too, so a failure placing a
    // session (or an allocation failure folding it) undercounted the report
    // as "unreadable" instead of failing it.
    Harness harness;
    StoreLegacy(harness);
    ProjectScope scope("/work/repo", [] {
        return ProjectLookup([](const std::string&) -> std::optional<std::string> {
            throw std::runtime_error("lookup failed");
        });
    });
    CHECK_THROWS_AS(CollectStoredTurns(harness.store, &scope), std::runtime_error);
}

TEST_CASE("bucket windows are clamped to the most one report holds, whatever the caller asks",
          "[cost_tracker][spend][regression]") {
    const auto buckets =
        SpendBuckets(SpendPeriod::kHour, 100000, kNow, FixedUtcOffset(seconds{0}));
    CHECK(buckets.size() == static_cast<std::size_t>(kMaxSpendBuckets));
    CHECK(buckets.back().end_unix_ms > kNow);   // still the last one holding now
}

TEST_CASE("the endpoint's spend method answers JSON, text, and refuses bad requests",
          "[cost_tracker][spend][rpc]") {
    Harness harness;
    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 18, 9), "m1", 1'000'000, 0));
    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 18, 10), "mystery", 5, 5));
    CostRpcService service(harness.store, harness.rates, CostSettings{}, harness.in_flight,
                           harness.index, FixedClock(kNow));

    const auto reply = service.Handle("spend", R"({"by": "day", "last": 3})");
    REQUIRE(reply.ok);
    const auto body = nlohmann::json::parse(reply.payload);
    CHECK(body.at("by") == "day");
    CHECK(body.at("currency") == "USD");
    REQUIRE(body.at("buckets").size() == 3);
    const auto& today = body.at("buckets").at(2);
    CHECK(today.at("label") == "2026-12-18 Fri");
    CHECK(today.at("start") == Utc(2026, 12, 18));
    CHECK(today.at("end") == Utc(2026, 12, 19));
    CHECK(today.at("turns") == 2);
    CHECK(today.at("unpriced_turns") == 1);
    CHECK(today.at("cost") == 2.0);
    CHECK(today.at("cost_known") == false);
    CHECK(today.at("input_tokens") == 1'000'005);
    REQUIRE(today.at("models").size() == 2);
    CHECK(today.at("models").at(0).at("model") == "m1");
    CHECK(today.at("models").at(0).at("cost_known") == true);
    CHECK(body.at("buckets").at(0).at("turns") == 0);
    CHECK(body.at("total").at("turns") == 2);
    CHECK(body.at("current").at("week").at("label") == "2026-W51");
    CHECK(body.at("current").at("month").at("turns") == 2);
    CHECK(body.at("skipped_sessions") == 0);

    // The default window, per period.
    const auto defaulted = nlohmann::json::parse(service.Handle("spend", R"({"by": "hour"})").payload);
    CHECK(defaulted.at("buckets").size() == static_cast<std::size_t>(DefaultSpendBuckets(SpendPeriod::kHour)));

    const auto text = service.Handle("spend", R"({"by": "day", "last": 2, "format": "text"})");
    REQUIRE(text.ok);
    CHECK(text.payload.find("2026-12-18 Fri") != std::string::npos);
    CHECK(text.payload.find(">= $2.0000") != std::string::npos);
    CHECK_THROWS(nlohmann::json::parse(text.payload));

    CHECK(!service.Handle("spend", "{}").ok);
    CHECK(!service.Handle("spend", R"({"by": "fortnight"})").ok);
    CHECK(!service.Handle("spend", R"({"by": "day", "last": 0})").ok);
    CHECK(!service.Handle("spend", R"({"by": "day", "last": 367})").ok);
    CHECK(!service.Handle("spend", R"({"by": "day", "last": "3"})").ok);
    CHECK(!service.Handle("spend", R"({"by": "day", "format": "csv"})").ok);
    CHECK(service.Handle("spend", R"({"by": "day", "last": 366})").ok);
}

TEST_CASE("the spend cache rebuilds on a stored turn, a rates change, a new hour or a new "
          "request -- not per poll",
          "[cost_tracker][spend]") {
    Harness harness;
    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 18, 9), "m1", 1'000'000, 0));
    std::int64_t now = kNow;
    const SpendClock clock{[&now] { return now; }, FixedUtcOffset(seconds{0})};
    SpendReportCache cache;
    const auto window = [&](int count = 3) {
        return cache.Get(harness.store, harness.rates, SpendPeriod::kDay, count, clock).window;
    };
    CHECK(window().total_turns == 1);

    // Straight into the storage, past every CostStore: no generation moves.
    const auto write_unseen = [&harness](const std::vector<std::int64_t>& at) {
        nlohmann::json turns = nlohmann::json::array();
        for (const auto when : at) {
            turns.push_back({{"model", "m1"}, {"at", when}, {"in", 1'000'000}, {"out", 0},
                             {"cr", 0}, {"cw", 0}, {"reported", true}});
        }
        harness.storage.Set(kStorageNamespace, std::string(kSessionKeyPrefix) + "s2",
                            nlohmann::json{{"parent_session_id", ""},
                                           {"project_root", ""},
                                           {"turns", std::move(turns)}}
                                .dump());
    };
    // A write no CostStore made (straight into the storage) bumps no
    // generation, so it is unseen: the poll was served from the cache, not
    // from a fresh read. (A second CostStore over the same storage shares the
    // generation, and is seen at once -- cost_tracker_project_test.cpp.)
    write_unseen({Utc(2026, 12, 18, 10)});
    CHECK(window().total_turns == 1);

    now = Utc(2026, 12, 18, 15);  // the local hour turned
    CHECK(window().total_turns == 2);

    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 18, 14), "m1", 1'000'000, 0));
    CHECK(window().total_turns == 3);
    CHECK(window().total_cost == 6.0);

    harness.rates.SetConfigRates(nlohmann::json::parse(R"({"m1": {"input": 4.0, "output": 8.0}})"));
    CHECK(window().total_cost == 12.0);

    write_unseen({Utc(2026, 12, 18, 10), Utc(2026, 12, 18, 11)});
    CHECK(window().total_turns == 3);   // unseen: the same request is still the cache's
    CHECK(window(2).total_turns == 4);  // a different window is a fresh build
}

TEST_CASE("/cost by renders the period table, the window by model, and refuses bad forms",
          "[cost_tracker][spend][commands]") {
    Harness harness;
    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 16, 9), "m1", 1'000'000, 0));
    harness.store.AppendTurn("s1", "", "", TurnAt(Utc(2026, 12, 18, 9), "mystery", 5, 5));
    testing::CommandFixture fixture;
    fixture.registry.Register(
        std::make_unique<CostCommand>(harness.store, harness.rates, harness.in_flight, FixedClock(kNow)));

    const auto result = fixture.Run("cost", {"by", "day", "3"});
    REQUIRE(result.status == Status::kOk);
    const std::string& text = result.message;
    // Header, then the three days oldest first.
    const auto header = text.find("day ");
    const auto first = text.find("2026-12-16 Wed");
    const auto empty = text.find("2026-12-17 Thu");
    const auto last = text.find("2026-12-18 Fri");
    REQUIRE(header != std::string::npos);
    REQUIRE(first != std::string::npos);
    REQUIRE(empty != std::string::npos);
    REQUIRE(last != std::string::npos);
    CHECK(header < first);
    CHECK(first < empty);
    CHECK(empty < last);
    // The empty day is dashes; the unpriced one is "?" with its count.
    const std::string empty_row = text.substr(empty, text.find('\n', empty) - empty);
    CHECK(empty_row.find('-') != std::string::npos);
    CHECK(empty_row.find('$') == std::string::npos);
    const std::string last_row = text.substr(last, text.find('\n', last) - last);
    CHECK(last_row.find('?') != std::string::npos);
    CHECK(text.find("unpriced") != std::string::npos);
    CHECK(text.find("$2.0000") != std::string::npos);
    CHECK(text.find("last 3 days by model:") != std::string::npos);
    CHECK(text.find("mystery") != std::string::npos);
    // Nothing partial in the window: no partial column.
    CHECK(text.find("partial") == std::string::npos);

    // A partly-reported turn (a failed one): its day is a floor, and the
    // partial column says why.
    TurnRecord failed = TurnAt(Utc(2026, 12, 17, 9), "m1", 1'000'000, 0);
    failed.usage.usage_partial = true;
    harness.store.AppendTurn("s2", "", "", failed);
    const auto with_partial = fixture.Run("cost", {"by", "day", "3"});
    REQUIRE(with_partial.status == Status::kOk);
    const std::string& partial_text = with_partial.message;
    const auto mid = partial_text.find("2026-12-17 Thu");
    REQUIRE(mid != std::string::npos);
    const std::string mid_row = partial_text.substr(mid, partial_text.find('\n', mid) - mid);
    CHECK(mid_row.find(">= $") != std::string::npos);
    // The partial column is last, after unpriced, and the row's count is 1.
    const auto header_row = partial_text.substr(partial_text.find("day "),
                                                 partial_text.find('\n', partial_text.find("day ")) -
                                                     partial_text.find("day "));
    const auto unpriced_at = header_row.find("unpriced");
    const auto partial_at = header_row.find("partial");
    REQUIRE(unpriced_at != std::string::npos);
    REQUIRE(partial_at != std::string::npos);
    CHECK(unpriced_at < partial_at);
    const auto last_cell = mid_row.find_last_not_of(' ');
    REQUIRE(last_cell != std::string::npos);
    CHECK(mid_row[last_cell] == '1');

    // No count: the period's default window.
    const auto month = fixture.Run("cost", {"by", "month"});
    REQUIRE(month.status == Status::kOk);
    CHECK(month.message.find("2026-01") != std::string::npos);
    CHECK(month.message.find("2026-12") != std::string::npos);

    const auto quiet = fixture.Run("cost", {"by", "hour", "1"});
    REQUIRE(quiet.status == Status::kOk);
    CHECK(quiet.message.find("no recorded cost in the last 1 hour\n") != std::string::npos);

    CHECK(fixture.Run("cost", {"by"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"by", "fortnight"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"by", "day", "0"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"by", "day", "3x"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"by", "day", "367"}).status == Status::kError);
    CHECK(fixture.Run("cost", {"by", "day", "3", "4"}).message.find("usage") !=
          std::string::npos);
}
