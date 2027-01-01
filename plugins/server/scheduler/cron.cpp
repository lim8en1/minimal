#include "cron.hpp"

#include <array>
#include <cctype>
#include <charconv>
#include <ctime>
#include <utility>
#include <vector>

#include "policy.hpp"

namespace minimal::scheduler {

namespace {

// One field's bounds and, for month and weekday, its names (index = value).
struct FieldSpec {
    const char* name;
    int low;
    int high;
    const char* const* names;  // null: numbers only
    int names_from;            // the value names[0] stands for
};

// The cron fields (crontab(5)): their ranges and names are the format's.
// NOLINTBEGIN(readability-magic-numbers)
constexpr std::array<const char*, 12> kMonthNames = {"jan", "feb", "mar", "apr", "may", "jun",
                                                     "jul", "aug", "sep", "oct", "nov", "dec"};
constexpr std::array<const char*, 7> kWeekdayNames = {"sun", "mon", "tue", "wed",
                                                      "thu", "fri", "sat"};
constexpr std::array<FieldSpec, 5> kFields = {{
    {"minute", 0, 59, nullptr, 0},
    {"hour", 0, 23, nullptr, 0},
    {"day of month", 1, 31, nullptr, 0},
    {"month", 1, 12, kMonthNames.data(), 1},
    {"day of week", 0, 7, kWeekdayNames.data(), 0},  // 7 is Sunday again
}};
constexpr std::size_t kNameCount[] = {0, 0, 0, kMonthNames.size(), kWeekdayNames.size()};
// Noon: a date normalized at noon is never moved by a daylight-saving jump,
// which happens at night.
constexpr int kNoon = 12;
constexpr int kMinutesPerHour = 60;
// NOLINTEND(readability-magic-numbers)

// The macros: what each stands for.
constexpr std::array<std::pair<std::string_view, std::string_view>, 7> kMacros = {{
    {"@yearly", "0 0 1 1 *"},
    {"@annually", "0 0 1 1 *"},
    {"@monthly", "0 0 1 * *"},
    {"@weekly", "0 0 * * 0"},
    {"@daily", "0 0 * * *"},
    {"@midnight", "0 0 * * *"},
    {"@hourly", "0 * * * *"},
}};

std::string Lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// A value of the field: a number, or one of its names.
std::optional<int> Value(std::string_view token, std::size_t field) {
    const FieldSpec& spec = kFields[field];
    int value = 0;
    const auto* end = token.data() + token.size();
    const auto [ptr, ec] = std::from_chars(token.data(), end, value);
    if (ec == std::errc() && ptr == end) return value;
    if (spec.names == nullptr) return std::nullopt;
    const std::string lower = Lower(token);
    for (std::size_t i = 0; i < kNameCount[field]; ++i) {
        if (lower == spec.names[i]) return spec.names_from + static_cast<int>(i);
    }
    return std::nullopt;
}

// Sets every value one comma-separated item of `field` covers.
bool ParseItem(std::string_view item, std::size_t field, std::vector<bool>& set,
               std::string& error) {
    const FieldSpec& spec = kFields[field];
    const auto fail = [&](const std::string& why) {
        error = std::string(spec.name) + " \"" + std::string(item) + "\": " + why;
        return false;
    };
    std::string_view range = item;
    int step = 1;
    if (const auto slash = item.find('/'); slash != std::string_view::npos) {
        range = item.substr(0, slash);
        const std::string_view step_text = item.substr(slash + 1);
        const auto* end = step_text.data() + step_text.size();
        const auto [ptr, ec] = std::from_chars(step_text.data(), end, step);
        if (step_text.empty() || ec != std::errc() || ptr != end || step < 1) {
            return fail("a step is a whole number of at least 1");
        }
    }
    int low = spec.low;
    int high = spec.high;
    if (range == "*") {
        // Every value; a weekday `*` stops at 6, its 7 being Sunday again.
        if (field == 4) high = 6;  // NOLINT(readability-magic-numbers): Saturday
    } else if (const auto dash = range.find('-'); dash != std::string_view::npos) {
        const auto from = Value(range.substr(0, dash), field);
        const auto to = Value(range.substr(dash + 1), field);
        if (!from || !to) return fail("not a range of values");
        low = *from;
        high = *to;
        if (low > high) return fail("a range runs low to high");
    } else {
        const auto value = Value(range, field);
        if (!value) return fail("not a value");
        low = *value;
        // `N/STEP` runs from N to the field's end; a bare N is N alone.
        if (item.find('/') == std::string_view::npos) high = low;
    }
    // Both ends: `N/STEP` takes its end from the field, so an N past it
    // would otherwise slip through as an empty item.
    if (low < spec.low || low > spec.high || high < spec.low || high > spec.high) {
        return fail("outside " + std::to_string(spec.low) + "-" + std::to_string(spec.high));
    }
    // A step past the range sets `low` alone; counting by distance, never
    // past `high`, keeps a huge step from overflowing.
    for (int v = low;; v += step) {
        set[static_cast<std::size_t>(v)] = true;
        if (high - v < step) break;
    }
    return true;
}

}  // namespace

std::optional<CronSchedule> CronSchedule::Parse(std::string_view text, std::string& error) {
    CronSchedule cron;
    cron.text_ = std::string(text);
    std::string expanded = Lower(text);
    while (!expanded.empty() && std::isspace(static_cast<unsigned char>(expanded.back())) != 0) {
        expanded.pop_back();
    }
    while (!expanded.empty() && std::isspace(static_cast<unsigned char>(expanded.front())) != 0) {
        expanded.erase(expanded.begin());
    }
    if (!expanded.empty() && expanded.front() == '@') {
        bool known = false;
        for (const auto& [name, meaning] : kMacros) {
            if (expanded == name) {
                expanded = std::string(meaning);
                known = true;
                break;
            }
        }
        if (!known) {
            error = "unknown macro \"" + std::string(text) +
                    "\" (@yearly, @annually, @monthly, @weekly, @daily, @midnight, @hourly)";
            return std::nullopt;
        }
    }
    std::vector<std::string> fields;
    std::string current;
    for (const char c : expanded) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!current.empty()) fields.push_back(std::move(current));
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty()) fields.push_back(std::move(current));
    if (fields.size() != kFields.size()) {
        error = "a cron expression has 5 fields: minute hour day-of-month month day-of-week";
        return std::nullopt;
    }

    for (std::size_t f = 0; f < kFields.size(); ++f) {
        std::vector<bool> set(static_cast<std::size_t>(kFields[f].high) + 1, false);
        std::string_view rest = fields[f];
        while (true) {
            const auto comma = rest.find(',');
            const std::string_view item = rest.substr(0, comma);
            if (item.empty()) {
                error = std::string(kFields[f].name) + " \"" + fields[f] + "\": an empty item";
                return std::nullopt;
            }
            if (!ParseItem(item, f, set, error)) return std::nullopt;
            if (comma == std::string_view::npos) break;
            rest = rest.substr(comma + 1);
        }
        for (std::size_t v = 0; v < set.size(); ++v) {
            if (!set[v]) continue;
            switch (f) {
                case 0: cron.minutes_.set(v); break;
                case 1: cron.hours_.set(v); break;
                case 2: cron.days_.set(v); break;
                case 3: cron.months_.set(v); break;
                default: cron.weekdays_.set(v % cron.weekdays_.size()); break;  // 7 is 0
            }
        }
    }
    // The tradition's test for "restricted": the field does not start with `*`.
    cron.days_restricted_ = fields[2].front() != '*';
    cron.weekdays_restricted_ = fields[4].front() != '*';

    // One that never fires is a mistake to say now, not a schedule that
    // silently waits forever (February 30). Any date will do: the search
    // spans every weekday and leap year a real expression needs.
    if (!cron.NextAfter(0).has_value()) {
        error = "\"" + std::string(text) + "\" never fires";
        return std::nullopt;
    }
    return cron;
}

bool CronSchedule::DayMatches(int day_of_month, int month, int weekday) const {
    if (!months_.test(static_cast<std::size_t>(month))) return false;
    const bool day = days_.test(static_cast<std::size_t>(day_of_month));
    const bool week = weekdays_.test(static_cast<std::size_t>(weekday));
    // Both restricted: either one matches (crontab(5)). Otherwise both must,
    // the unrestricted one matching every day.
    if (days_restricted_ && weekdays_restricted_) return day || week;
    return day && week;
}

std::optional<std::int64_t> CronSchedule::NextAfter(std::int64_t after_unix_s) const {
    const auto after = static_cast<std::time_t>(after_unix_s);
    std::tm start{};
    if (localtime_r(&after, &start) == nullptr) return std::nullopt;
    for (int offset = 0; offset <= kCronSearchDays; ++offset) {
        // The date `offset` days on, normalized at noon.
        std::tm date{};
        date.tm_year = start.tm_year;
        date.tm_mon = start.tm_mon;
        date.tm_mday = start.tm_mday + offset;
        date.tm_hour = kNoon;
        date.tm_isdst = -1;
        if (std::mktime(&date) == static_cast<std::time_t>(-1)) return std::nullopt;
        if (!DayMatches(date.tm_mday, date.tm_mon + 1, date.tm_wday)) continue;
        // Ascending wall-clock order is ascending time but for a skipped
        // hour: its candidates move past the jump, maybe beyond a real run
        // after it (a 30-minute jump). So the earliest of the candidates
        // within kMaxDstShiftMinutes of the first one found.
        std::optional<std::time_t> best;
        int first_found = -1;  // wall-clock minute of the day
        for (std::size_t hour = 0; hour < hours_.size(); ++hour) {
            if (!hours_.test(hour)) continue;
            for (std::size_t minute = 0; minute < minutes_.size(); ++minute) {
                if (!minutes_.test(minute)) continue;
                const int wall = static_cast<int>(hour * kMinutesPerHour + minute);
                if (first_found >= 0 && wall - first_found > kMaxDstShiftMinutes) {
                    return static_cast<std::int64_t>(*best);
                }
                std::tm at{};
                at.tm_year = date.tm_year;
                at.tm_mon = date.tm_mon;
                at.tm_mday = date.tm_mday;
                at.tm_hour = static_cast<int>(hour);
                at.tm_min = static_cast<int>(minute);
                at.tm_isdst = -1;
                // A skipped local time comes back as the moment after the
                // jump; a repeated one as one of its two moments. Strictly
                // after `after` either way: the same moment never fires twice.
                const std::time_t when = std::mktime(&at);
                if (when != static_cast<std::time_t>(-1) && when > after) {
                    if (!best) first_found = wall;
                    if (!best || when < *best) best = when;
                }
            }
        }
        if (best) return static_cast<std::int64_t>(*best);
    }
    return std::nullopt;
}

}  // namespace minimal::scheduler
