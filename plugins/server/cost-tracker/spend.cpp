#include "spend.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <exception>
#include <functional>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "minimal/common/logger.hpp"
#include "policy.hpp"

namespace minimal::cost_tracker {
namespace {

using std::chrono::days;
using std::chrono::hours;
using std::chrono::milliseconds;
using std::chrono::months;
using std::chrono::seconds;
using std::chrono::sys_days;
using std::chrono::sys_seconds;
using std::chrono::weeks;

// A local civil time is carried as a sys_seconds whose "UTC" reading IS the
// local wall clock -- the calendar arithmetic (floor to the day, the
// Monday, the 1st of the month) is then plain sys_days arithmetic. Only
// ToUtc() turns one back into an instant.
sys_seconds ToLocal(sys_seconds at, const UtcOffset& utc_offset) { return at + utc_offset(at); }

// The instant whose local wall clock reads `local`, from the offsets in
// effect around it. Read twice -- a DST fall-back repeats the hour -- the
// earlier instant: a bucket starts at the first local midnight. Skipped --
// a spring-forward jump over it, in zones whose clocks jump at midnight --
// the first instant past the jump: the candidates then bracket it, and a
// bisection finds it. A two-pass guess alone lands on the later repeat, or
// before a jump on the previous local day.
sys_seconds ToUtc(sys_seconds local, const UtcOffset& utc_offset) {
    // Past any DST shift either way: no zone shifts by more than 2 hours.
    constexpr hours kDstReach{3};  // NOLINT(readability-magic-numbers): a fact, above
    const sys_seconds guess = local - utc_offset(local);
    std::vector<sys_seconds> candidates;
    for (const sys_seconds probe : {guess - kDstReach, guess, guess + kDstReach}) {
        candidates.push_back(local - utc_offset(probe));
    }
    std::optional<sys_seconds> earliest;
    for (const sys_seconds candidate : candidates) {
        if (ToLocal(candidate, utc_offset) != local) continue;
        if (!earliest || candidate < *earliest) earliest = candidate;
    }
    if (earliest) return *earliest;
    sys_seconds low = *std::min_element(candidates.begin(), candidates.end());
    sys_seconds high = *std::max_element(candidates.begin(), candidates.end());
    if (ToLocal(high, utc_offset) < local) return candidates[1];  // no bracket: not a gap
    while (low < high) {
        const sys_seconds middle = low + (high - low) / 2;
        if (ToLocal(middle, utc_offset) >= local) {
            high = middle;
        } else {
            low = middle + seconds{1};
        }
    }
    return high;
}

std::int64_t ToUnixMs(sys_seconds at) {
    return std::chrono::duration_cast<milliseconds>(at.time_since_epoch()).count();
}

sys_seconds FromUnixMs(std::int64_t unix_ms) {
    return std::chrono::floor<seconds>(sys_seconds{} + milliseconds{unix_ms});
}

// The boundary `steps` periods after the current bucket's start (negative:
// before it). Hours step in absolute time from the local hour's start, so a
// DST change neither merges nor drops an hour; days, weeks and months step
// on the local calendar, so each starts at a local midnight. The hours
// assume a whole-hour shift: in a zone whose DST moves the clock by half an
// hour (Lord Howe), the hour buckets on the far side of the change start at
// the half hour and are labelled by it.
sys_seconds Boundary(SpendPeriod period, sys_seconds now, int steps, const UtcOffset& utc_offset) {
    const sys_seconds local_now = ToLocal(now, utc_offset);
    const sys_days today = std::chrono::floor<days>(local_now);
    switch (period) {
        case SpendPeriod::kHour: {
            const sys_seconds hour_start =
                now - (local_now - std::chrono::floor<hours>(local_now));
            return hour_start + hours{steps};
        }
        case SpendPeriod::kDay:
            return ToUtc(sys_seconds{today + days{steps}}, utc_offset);
        case SpendPeriod::kWeek: {
            // ISO weeks start on Monday; weekday difference is in [0, 6].
            const sys_days monday = today - (std::chrono::weekday{today} - std::chrono::Monday);
            return ToUtc(sys_seconds{monday + weeks{steps}}, utc_offset);
        }
        case SpendPeriod::kMonth: {
            const std::chrono::year_month_day date{today};
            const auto month = date.year() / date.month() + months{steps};
            return ToUtc(sys_seconds{sys_days{month / 1}}, utc_offset);
        }
    }
    return now;
}

std::string Label(SpendPeriod period, sys_seconds start, const UtcOffset& utc_offset) {
    const sys_seconds local = ToLocal(start, utc_offset);
    const sys_days day = std::chrono::floor<days>(local);
    const std::chrono::year_month_day date{day};
    const int year = static_cast<int>(date.year());
    const unsigned month = static_cast<unsigned>(date.month());
    const unsigned mday = static_cast<unsigned>(date.day());
    std::array<char, sizeof("-2147483648-W99 Mon 00:00")> text{};
    switch (period) {
        case SpendPeriod::kHour: {
            // `local - day` is under a day, so the modulo changes nothing: it
            // bounds the value where -Wformat-truncation can see it.
            const auto hour = std::chrono::floor<hours>(local - day).count() % 24;
            std::snprintf(text.data(), text.size(), "%04d-%02u-%02u %02lld:00", year, month, mday,
                          static_cast<long long>(hour));
            break;
        }
        case SpendPeriod::kDay: {
            // weekday::c_encoding() order.
            static constexpr const char* kNames[] = {"Sun", "Mon", "Tue", "Wed",
                                                     "Thu", "Fri", "Sat"};
            std::snprintf(text.data(), text.size(), "%04d-%02u-%02u %s", year, month, mday,
                          kNames[std::chrono::weekday{day}.c_encoding()]);
            break;
        }
        case SpendPeriod::kWeek: {
            // The ISO week-numbering year is the one its Thursday falls in;
            // week 1 is the week holding that year's first Thursday.
            const sys_days thursday = day + days{3};
            const auto iso_year = std::chrono::year_month_day{thursday}.year();
            const auto week =
                (thursday - sys_days{iso_year / std::chrono::January / 1}) / weeks{1} + 1;
            std::snprintf(text.data(), text.size(), "%04d-W%02lld", static_cast<int>(iso_year),
                          static_cast<long long>(week));
            break;
        }
        case SpendPeriod::kMonth:
            std::snprintf(text.data(), text.size(), "%04d-%02u", year, month);
            break;
    }
    return text.data();
}

// "UTC+01:00": the offset a repeated local hour is told apart by.
std::string OffsetLabel(seconds offset) {
    const seconds magnitude = offset < seconds{0} ? -offset : offset;
    const auto whole_hours = std::chrono::floor<hours>(magnitude);
    // The minutes past the whole hour, [0, 59], spelled as a remainder so
    // -Wformat-truncation sees that bound too.
    const auto minutes = (magnitude % hours{1}) / std::chrono::minutes{1};
    std::array<char, sizeof("UTC+-9223372036854775807:00")> text{};
    std::snprintf(text.data(), text.size(), "UTC%c%02lld:%02lld",
                  offset < seconds{0} ? '-' : '+', static_cast<long long>(whole_hours.count()),
                  static_cast<long long>(minutes));
    return text.data();
}

// One report's buckets, folded a turn at a time: each turn is priced once
// and lands in its bucket, the window and each "current" period it falls in
// -- never copied, so a report over the whole store holds one session's
// blob at a time, whatever its window.
class SpendFold {
public:
    SpendFold(SpendPeriod period, int count, std::int64_t now_unix_ms, const UtcOffset& utc_offset,
              const RateResolver& resolve)
        : period_(period),
          bounds_(SpendBuckets(period, count, now_unix_ms, utc_offset)),
          per_bucket_(bounds_.size()),
          rate_(resolve) {
        for (const SpendPeriod current :
             {SpendPeriod::kHour, SpendPeriod::kDay, SpendPeriod::kWeek, SpendPeriod::kMonth}) {
            current_.push_back(
                {current, SpendBuckets(current, 1, now_unix_ms, utc_offset).front(), {}});
        }
    }

    void Add(const TurnRecord& turn) {
        std::optional<std::optional<Rate>> rate;  // resolved on first use
        const auto priced = [&]() -> const std::optional<Rate>& {
            if (!rate) {
                rate.emplace(turn.usage.usage_reported ? rate_(turn.provider, turn.model)
                                                       : std::nullopt);
            }
            return *rate;
        };
        // The first bucket whose end lies past the turn holds it, when its
        // start does not lie past it too (older than the window).
        const auto it = std::upper_bound(
            bounds_.begin(), bounds_.end(), turn.at_unix_ms,
            [](std::int64_t at, const SpendBucketBounds& bucket) { return at < bucket.end_unix_ms; });
        if (it != bounds_.end() && turn.at_unix_ms >= it->start_unix_ms) {
            per_bucket_[static_cast<std::size_t>(std::distance(bounds_.begin(), it))].Add(turn,
                                                                                         priced());
            window_.Add(turn, priced());
        }
        for (auto& current : current_) {
            if (turn.at_unix_ms >= current.bounds.start_unix_ms &&
                turn.at_unix_ms < current.bounds.end_unix_ms) {
                current.totals.Add(turn, priced());
            }
        }
    }

    SpendReport Finish() {
        SpendReport report;
        report.period = period_;
        report.buckets.reserve(bounds_.size());
        for (std::size_t i = 0; i < bounds_.size(); ++i) {
            report.buckets.push_back({std::move(bounds_[i]), per_bucket_[i].Finish()});
        }
        report.window = window_.Finish();
        for (auto& current : current_) {
            report.current.emplace_back(
                current.period, SpendBucket{std::move(current.bounds), current.totals.Finish()});
        }
        return report;
    }

private:
    struct Current {
        SpendPeriod period;
        SpendBucketBounds bounds;
        TotalsAccumulator totals;
    };
    SpendPeriod period_;
    std::vector<SpendBucketBounds> bounds_;
    std::vector<TotalsAccumulator> per_bucket_;
    TotalsAccumulator window_;
    std::vector<Current> current_;
    RateMemo rate_;
};

}  // namespace

std::optional<SpendPeriod> ParseSpendPeriod(std::string_view name) {
    if (name == "hour") return SpendPeriod::kHour;
    if (name == "day") return SpendPeriod::kDay;
    if (name == "week") return SpendPeriod::kWeek;
    if (name == "month") return SpendPeriod::kMonth;
    return std::nullopt;
}

const char* SpendPeriodName(SpendPeriod period) {
    switch (period) {
        case SpendPeriod::kHour: return "hour";
        case SpendPeriod::kDay: return "day";
        case SpendPeriod::kWeek: return "week";
        case SpendPeriod::kMonth: return "month";
    }
    return "";
}

int DefaultSpendBuckets(SpendPeriod period) {
    switch (period) {
        case SpendPeriod::kHour: return kDefaultSpendHours;
        case SpendPeriod::kDay: return kDefaultSpendDays;
        case SpendPeriod::kWeek: return kDefaultSpendWeeks;
        case SpendPeriod::kMonth: return kDefaultSpendMonths;
    }
    return kDefaultSpendDays;
}

std::string SpendCountError(std::int64_t count) {
    if (count >= 1 && count <= kMaxSpendBuckets) return {};
    return "the bucket count must be 1 to " + std::to_string(kMaxSpendBuckets);
}

UtcOffset FixedUtcOffset(std::chrono::seconds offset) {
    return [offset](sys_seconds) { return offset; };
}

std::chrono::seconds SystemUtcOffset(sys_seconds at) {
    const std::time_t time = std::chrono::system_clock::to_time_t(at);
    std::tm local{};
    // No zone to be had: UTC, rather than no report.
    if (localtime_r(&time, &local) == nullptr) return seconds{0};
    return seconds{local.tm_gmtoff};
}

SpendClock SpendClock::System() {
    return SpendClock{
        [] {
            return std::chrono::duration_cast<milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        },
        SystemUtcOffset};
}

std::vector<SpendBucketBounds> SpendBuckets(SpendPeriod period, int count,
                                            std::int64_t now_unix_ms,
                                            const UtcOffset& utc_offset) {
    std::vector<SpendBucketBounds> buckets;
    if (count <= 0) return buckets;
    // The callers validate (SpendCountError); clamped here all the same, so
    // no caller can make a report walk past what one may hold.
    count = std::min(count, kMaxSpendBuckets);
    buckets.reserve(static_cast<std::size_t>(count));
    const sys_seconds now = FromUnixMs(now_unix_ms);
    sys_seconds start = Boundary(period, now, 1 - count, utc_offset);
    for (int steps = 2 - count; steps <= 1; ++steps) {
        const sys_seconds end = Boundary(period, now, steps, utc_offset);
        buckets.push_back({ToUnixMs(start), ToUnixMs(end), Label(period, start, utc_offset)});
        // A DST fall-back repeats a local hour: both rows would read the same
        // with different totals. Each then names its UTC offset.
        if (buckets.size() > 1 && buckets.back().label == buckets[buckets.size() - 2].label) {
            for (const std::size_t i : {buckets.size() - 2, buckets.size() - 1}) {
                buckets[i].label += " " + OffsetLabel(utc_offset(FromUnixMs(buckets[i].start_unix_ms)));
            }
        }
        start = end;
    }
    return buckets;
}

SpendReport AggregateSpend(const std::vector<TurnRecord>& turns, SpendPeriod period, int count,
                           std::int64_t now_unix_ms, const UtcOffset& utc_offset,
                           const RateResolver& resolve) {
    SpendFold fold(period, count, now_unix_ms, utc_offset, resolve);
    for (const auto& turn : turns) fold.Add(turn);
    return fold.Finish();
}

StoredSessions ForEachStoredSession(
    const CostStore& store, ProjectScope* scope,
    const std::function<void(const std::string& session_id, const SessionHistory& history)>& visit) {
    StoredSessions stored;
    for (const auto& session_id : store.SessionIds()) {
        SessionHistory history;
        // Only the reads are "unreadable": a failure past them -- the scope,
        // the caller's fold -- is not a corrupt blob, and propagates.
        const auto unreadable = [&](const std::exception& error) {
            ++stored.skipped_sessions;
            minimal::common::DefaultLogger().warn(
                "cost-tracker: skipping unreadable cost history for session {}: {}", session_id,
                error.what());
        };
        // Scoped: the head alone places the session, so one out of scope is
        // never decoded whole.
        if (scope != nullptr) {
            SessionHistory fields;
            try {
                fields = store.LoadFields(session_id);
            } catch (const std::exception& error) {
                unreadable(error);
                continue;
            }
            if (!scope->Contains(session_id, fields)) continue;
        }
        try {
            history = store.Load(session_id);
        } catch (const std::exception& error) {
            unreadable(error);
            continue;
        }
        ++stored.sessions;
        visit(session_id, history);
    }
    if (scope != nullptr) stored.unplaced_sessions = scope->unplaced();
    return stored;
}

StoredTurns CollectStoredTurns(const CostStore& store, ProjectScope* scope) {
    StoredTurns stored;
    const StoredSessions counts =
        ForEachStoredSession(store, scope, [&](const std::string&, const SessionHistory& history) {
            stored.turns.insert(stored.turns.end(), history.turns.begin(), history.turns.end());
        });
    stored.sessions = counts.sessions;
    stored.skipped_sessions = counts.skipped_sessions;
    stored.unplaced_sessions = counts.unplaced_sessions;
    return stored;
}

namespace {

// The report, streamed: each session's turns folded as its blob is read.
SpendReport StreamSpendReport(const CostStore& store, const RateTable& rates, SpendPeriod period,
                              int count, std::int64_t now_unix_ms, const UtcOffset& utc_offset,
                              ProjectScope* scope) {
    const RateResolver resolve = rates.Resolver();
    SpendFold fold(period, count, now_unix_ms, utc_offset, resolve);
    const StoredSessions stored =
        ForEachStoredSession(store, scope, [&](const std::string&, const SessionHistory& history) {
            for (const auto& turn : history.turns) fold.Add(turn);
        });
    SpendReport report = fold.Finish();
    report.skipped_sessions = stored.skipped_sessions;
    report.unplaced_sessions = stored.unplaced_sessions;
    if (scope != nullptr) report.project = scope->root();
    return report;
}

}  // namespace

SpendReport BuildSpendReport(const CostStore& store, const RateTable& rates, SpendPeriod period,
                             int count, const SpendClock& clock, ProjectScope* scope) {
    return StreamSpendReport(store, rates, period, count, clock.now_unix_ms(), clock.utc_offset,
                             scope);
}

SpendReport SpendReportCache::Get(const CostStore& store, const RateTable& rates,
                                  SpendPeriod period, int count, const SpendClock& clock,
                                  ProjectScope* scope) {
    const std::int64_t now = clock.now_unix_ms();
    // The generations are read BEFORE the build: a write racing it bumps
    // past the stored key, so the next call rebuilds rather than keeping a
    // report that may have missed it.
    const Key key{period, count, store.history_generation(), rates.generation(),
                  SpendBuckets(SpendPeriod::kHour, 1, now, clock.utc_offset).front().start_unix_ms,
                  scope != nullptr ? scope->root() : std::string()};
    const std::lock_guard<std::mutex> lock(mu_);
    const bool expired = retry_at_unix_ms_.has_value() && now >= *retry_at_unix_ms_;
    if (key_ != key || expired) {
        report_ = StreamSpendReport(store, rates, period, count, now, clock.utc_offset, scope);
        report_.project = key.project;
        key_ = key;
        // A report that missed older histories' projects is kept only a
        // while: the listing is retried then, not on every poll.
        retry_at_unix_ms_.reset();
        if (scope != nullptr && !scope->complete()) {
            retry_at_unix_ms_ =
                now + std::chrono::duration_cast<std::chrono::milliseconds>(kIncompleteReportRetry)
                          .count();
        }
    }
    return report_;
}

}  // namespace minimal::cost_tracker
