#pragma once

// Spend by period: every stored turn, whichever session recorded it, bucketed
// by LOCAL calendar hour / day / ISO week (Monday first) / month. The `spend`
// method and `/cost by` both render a SpendReport. A ProjectScope narrows it
// to the sessions of one directory tree (project_scope.hpp).
//
// PURE BY INJECTION. The clock and the zone are parameters (SpendClock), so
// the tests pin "now" and a fixed UTC offset; production passes the system
// clock and the process's local zone (localtime_r's tm_gmtoff, DST included).
// The zone is asked per instant rather than once: a window that spans a DST
// change keeps every bucket on its own local midnight.
//
// NO DOUBLE COUNTING. A subagent's turns are stored under its own session id
// (its parent rides along in the blob), so a flat walk of every blob sees
// each turn exactly once -- unlike the "totals" roll-up, which sums a subtree
// on purpose. In-flight rounds are not included: they join when their turn
// completes and is stored.
//
// HONESTY. Each bucket is an Aggregate() over its turns -- the same function
// /cost uses -- so an unpriced turn (no rate, or unreported usage) is counted
// and flags the bucket's cost unknown, never priced as zero; a partly
// reported turn is priced and makes the bucket's cost a floor. An EMPTY bucket
// is a real zero: no turn happened in it.

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cost_model.hpp"
#include "cost_store.hpp"
#include "project_scope.hpp"

namespace minimal::cost_tracker {

enum class SpendPeriod { kHour, kDay, kWeek, kMonth };

// "hour", "day", "week", "month"; nullopt for anything else.
std::optional<SpendPeriod> ParseSpendPeriod(std::string_view name);
const char* SpendPeriodName(SpendPeriod period);
// The window when the caller names no count (policy.hpp).
int DefaultSpendBuckets(SpendPeriod period);
// "" when `count` is a usable bucket count (1..kMaxSpendBuckets), else why not.
std::string SpendCountError(std::int64_t count);

// The local zone's UTC offset in effect at an instant (local = utc + offset).
using UtcOffset = std::function<std::chrono::seconds(std::chrono::sys_seconds at)>;
UtcOffset FixedUtcOffset(std::chrono::seconds offset);
// The process's local zone, DST included.
std::chrono::seconds SystemUtcOffset(std::chrono::sys_seconds at);

struct SpendClock {
    std::function<std::int64_t()> now_unix_ms;
    UtcOffset utc_offset;
    static SpendClock System();
};

struct SpendBucketBounds {
    std::int64_t start_unix_ms = 0;  // inclusive
    std::int64_t end_unix_ms = 0;    // exclusive: the next bucket's start
    // Local time: "2026-12-18 14:00", "2026-12-18 Fri", "2026-W51", "2026-12".
    std::string label;
};

// `count` consecutive buckets, oldest first, the last one holding `now`.
std::vector<SpendBucketBounds> SpendBuckets(SpendPeriod period, int count,
                                            std::int64_t now_unix_ms,
                                            const UtcOffset& utc_offset);

struct SpendBucket {
    SpendBucketBounds bounds;
    SessionTotals totals;  // session ids empty: a bucket spans sessions
};

struct SpendReport {
    SpendPeriod period = SpendPeriod::kDay;
    std::vector<SpendBucket> buckets;  // oldest first
    SessionTotals window;              // every bucket together
    // The current hour, day, week and month, whatever `period` is: the
    // "today / this week / this month" line without three more requests.
    std::vector<std::pair<SpendPeriod, SpendBucket>> current;
    // Stored sessions whose blob could not be read: their turns are missing.
    int skipped_sessions = 0;
    // The project directory the report is scoped to; "" = every session.
    std::string project;
    // Under a project scope: older histories the session database could not
    // place (ProjectScope::unplaced) -- not counted, so the figures are low.
    int unplaced_sessions = 0;
};

// Turns outside the window (older, or stamped in the future) are left out.
SpendReport AggregateSpend(const std::vector<TurnRecord>& turns, SpendPeriod period, int count,
                           std::int64_t now_unix_ms, const UtcOffset& utc_offset,
                           const RateResolver& resolve);

// Every stored turn of every session `scope` holds (null: every session),
// how many sessions contributed, and how many blobs were unreadable --
// skipped and logged, the "list" and /cost all rule. An unreadable blob's
// project is unknowable, so it counts as skipped under any scope.
struct StoredTurns {
    std::vector<TurnRecord> turns;
    int sessions = 0;
    int skipped_sessions = 0;
    int unplaced_sessions = 0;  // ProjectScope::unplaced, under a scope
};
StoredTurns CollectStoredTurns(const CostStore& store, ProjectScope* scope = nullptr);

// The same walk without the vector: `visit` gets each held session's history
// as it is read, and the blob goes once it returns -- what a report over the
// whole store uses, so it never holds every turn at once. Only a failed read
// counts as unreadable; a throw from the scope or `visit` propagates.
struct StoredSessions {
    int sessions = 0;
    int skipped_sessions = 0;
    int unplaced_sessions = 0;
};
StoredSessions ForEachStoredSession(
    const CostStore& store, ProjectScope* scope,
    const std::function<void(const std::string& session_id, const SessionHistory& history)>& visit);

// CollectStoredTurns + AggregateSpend: what `spend` and `/cost by` answer.
SpendReport BuildSpendReport(const CostStore& store, const RateTable& rates, SpendPeriod period,
                             int count, const SpendClock& clock, ProjectScope* scope = nullptr);

// BuildSpendReport for a POLLED caller: the open spend panel asks every few
// seconds, and each build reads and decodes every stored session. A report
// depends only on the stored histories, the rates, the request, and the
// local hour `now` falls in (every bucket edge, day/week/month included, is
// a local hour start), so it is rebuilt only when one of those moves -- in
// practice once per completed turn, not once per poll. A project scope is
// part of the request: its resolved directory is in the key, and a report
// built while the session database could not place older histories is kept
// only for kIncompleteReportRetry -- then the listing is tried again, rather
// than on every poll. One entry: a panel shows one period and one scope at a
// time.
class SpendReportCache {
public:
    SpendReport Get(const CostStore& store, const RateTable& rates, SpendPeriod period, int count,
                    const SpendClock& clock, ProjectScope* scope = nullptr);

private:
    struct Key {
        SpendPeriod period = SpendPeriod::kDay;
        int count = 0;
        std::uint64_t history_generation = 0;
        std::uint64_t rates_generation = 0;
        std::int64_t hour_start_unix_ms = 0;
        std::string project;  // the scope's resolved root; "" = every session
        bool operator==(const Key&) const = default;
    };

    // Held across a build: a concurrent poll waits for the report being
    // built instead of building its own.
    std::mutex mu_;
    std::optional<Key> key_;
    // Set when the kept report is incomplete: past it, the key no longer
    // matches anything.
    std::optional<std::int64_t> retry_at_unix_ms_;
    SpendReport report_;
};

}  // namespace minimal::cost_tracker
