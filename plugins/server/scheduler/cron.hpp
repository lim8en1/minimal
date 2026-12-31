#pragma once

// A 5-field cron expression -- minute hour day-of-month month day-of-week --
// evaluated in the server's local time.
//
// The classic (Vixie) grammar, nothing more: each field a comma list of `*`,
// `N`, `N-M`, each with an optional `/STEP` (`N/STEP` runs N to the field's
// end); month and weekday names (`jan`, `mon`, any case); weekday 7 is Sunday
// like 0; and the macros @yearly (@annually), @monthly, @weekly, @daily
// (@midnight), @hourly. Two rules from that tradition hold: when BOTH day
// fields are restricted (neither starts with `*`) a day matches either, and
// a time a daylight-saving jump skips still runs that night, once, moved by
// the jump (02:30 on the night 02:00 becomes 03:00 runs at 03:30 -- and so a
// schedule naming both 02:30 and 03:30 runs once then). A repeated time runs
// once, at one of its two moments (the C library's choice).

#include <bitset>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace minimal::scheduler {

class CronSchedule {
public:
    // nullopt, with `error` saying what is wrong, for anything outside the
    // grammar above -- and for an expression that never fires (February 30).
    static std::optional<CronSchedule> Parse(std::string_view text, std::string& error);

    // The first matching minute strictly after `after_unix_s`, as Unix
    // seconds; nullopt when none falls within kCronSearchDays.
    std::optional<std::int64_t> NextAfter(std::int64_t after_unix_s) const;

    const std::string& text() const { return text_; }

private:
    CronSchedule() = default;
    bool DayMatches(int day_of_month, int month, int weekday) const;

    std::string text_;
    std::bitset<60> minutes_;   // NOLINT(readability-magic-numbers): 0-59
    std::bitset<24> hours_;     // NOLINT(readability-magic-numbers): 0-23
    std::bitset<32> days_;      // NOLINT(readability-magic-numbers): 1-31
    std::bitset<13> months_;    // NOLINT(readability-magic-numbers): 1-12
    std::bitset<7> weekdays_;   // NOLINT(readability-magic-numbers): 0-6, Sunday 0
    bool days_restricted_ = false;
    bool weekdays_restricted_ = false;
};

}  // namespace minimal::scheduler
