#include "local_time.hpp"

#include <cctype>
#include <ctime>

#include "minimal/common/clock.hpp"

namespace minimal::scheduler {

namespace {

// struct tm counts years from 1900 and months from 0 (C standard, <ctime>).
constexpr int kTmYearBase = 1900;  // NOLINT(readability-magic-numbers): struct tm's year origin

// The digits of text[at, at + count) as a number; nullopt unless all are digits.
std::optional<int> Digits(std::string_view text, std::size_t at, std::size_t count) {
    if (at + count > text.size()) return std::nullopt;
    int value = 0;
    for (std::size_t i = at; i < at + count; ++i) {
        const char c = text[i];
        if (std::isdigit(static_cast<unsigned char>(c)) == 0) return std::nullopt;
        value = value * 10 + (c - '0');  // NOLINT(readability-magic-numbers): decimal digits
    }
    return value;
}

}  // namespace

std::string FormatLocalMinute(std::int64_t unix_ms) {
    const std::time_t seconds = common::UnixMillisToTimeT(unix_ms);
    std::tm local{};
    // Room for any year a time_t holds, not only four digits: a stored
    // value is read back from disk and may be anything.
    char buffer[sizeof("-2147483648-12-31 23:59")];
    if (localtime_r(&seconds, &local) == nullptr ||
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local) == 0) {
        return "(an unknown time)";
    }
    return buffer;
}

std::optional<std::int64_t> ParseLocalMinute(std::string_view text, std::string& error) {
    // "YYYY-MM-DD HH:MM": the separators at fixed places, digits between.
    constexpr std::string_view kShape = "YYYY-MM-DD HH:MM";
    const auto shaped = [&] {
        if (text.size() != kShape.size()) return false;
        for (std::size_t i = 0; i < kShape.size(); ++i) {
            const char want = kShape[i];
            const char got = text[i];
            if (want == '-' || want == ':') {
                if (got != want) return false;
            } else if (want == ' ') {
                if (got != ' ' && got != 'T') return false;
            } else if (std::isdigit(static_cast<unsigned char>(got)) == 0) {
                return false;
            }
        }
        return true;
    };
    if (!shaped()) {
        error = "a time is local \"YYYY-MM-DD HH:MM\", like \"2027-01-15 09:30\"";
        return std::nullopt;
    }
    // Offsets into kShape: YYYY at 0, MM at 5, DD at 8, HH at 11, MM at 14.
    // NOLINTBEGIN(readability-magic-numbers): field offsets of kShape above
    const int year = *Digits(text, 0, 4);
    const int month = *Digits(text, 5, 2);
    const int day = *Digits(text, 8, 2);
    const int hour = *Digits(text, 11, 2);
    const int minute = *Digits(text, 14, 2);
    // NOLINTEND(readability-magic-numbers)
    std::tm local{};
    local.tm_year = year - kTmYearBase;
    local.tm_mon = month - 1;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_isdst = -1;
    std::tm asked = local;
    const std::time_t seconds = std::mktime(&local);
    // mktime normalizes what does not exist (February 30 becomes March 2):
    // the date must come back as asked. The time may move -- a local time a
    // daylight-saving jump skips is the one moment that legitimately does.
    if (seconds == static_cast<std::time_t>(-1) || local.tm_year != asked.tm_year ||
        local.tm_mon != asked.tm_mon || local.tm_mday != asked.tm_mday ||
        hour > 23 || minute > 59) {  // NOLINT(readability-magic-numbers): a day's hours and an hour's minutes
        error = "\"" + std::string(text) + "\" is not a date and time that exists";
        return std::nullopt;
    }
    return common::SecondsToMillis(static_cast<std::int64_t>(seconds));
}

}  // namespace minimal::scheduler
