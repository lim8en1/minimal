#include "minimal/config/retention.hpp"

#include <charconv>
#include <chrono>
#include <limits>

#include "minimal/config/policy.hpp"

namespace minimal::config {
namespace {

// NOLINTBEGIN(readability-magic-numbers) -- the calendar's units, not
// judgment calls.
constexpr std::int64_t kSecondsPerMinute = std::chrono::seconds(std::chrono::minutes(1)).count();
constexpr std::int64_t kSecondsPerHour = std::chrono::seconds(std::chrono::hours(1)).count();
constexpr std::int64_t kSecondsPerDay = std::chrono::seconds(std::chrono::days(1)).count();
constexpr std::int64_t kSecondsPerWeek = std::chrono::seconds(std::chrono::weeks(1)).count();
// NOLINTEND(readability-magic-numbers)

}  // namespace

std::optional<std::int64_t> ParseRetentionDuration(std::string_view text) {
    if (text == "0") return 0;
    if (text.size() < 2) return std::nullopt;
    std::int64_t unit = 0;
    switch (text.back()) {
        case 'm': unit = kSecondsPerMinute; break;
        case 'h': unit = kSecondsPerHour; break;
        case 'd': unit = kSecondsPerDay; break;
        case 'w': unit = kSecondsPerWeek; break;
        default: return std::nullopt;
    }
    const std::string_view digits = text.substr(0, text.size() - 1);
    // from_chars takes a sign; a duration has none ("-0d" is not "0").
    if (digits.empty() || digits.front() < '0' || digits.front() > '9') return std::nullopt;
    std::int64_t count = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), count);
    if (ec != std::errc() || end != digits.data() + digits.size() || count < 0) {
        return std::nullopt;
    }
    if (count > std::numeric_limits<std::int64_t>::max() / unit) return std::nullopt;
    return count * unit;
}

std::string FormatRetentionDuration(std::int64_t seconds) {
    if (seconds <= 0) return "0";
    // Days, never weeks: a class written "7d" reads back as "7d".
    for (const auto& [unit, suffix] :
         {std::pair{kSecondsPerDay, 'd'}, std::pair{kSecondsPerHour, 'h'},
          std::pair{kSecondsPerMinute, 'm'}}) {
        if (seconds % unit == 0) return std::to_string(seconds / unit) + suffix;
    }
    // Sub-minute durations cannot be configured; round up rather than show 0.
    return std::to_string(seconds / kSecondsPerMinute + 1) + "m";
}

bool IsRetentionClassName(std::string_view name) {
    if (name.empty()) return false;
    const auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (!alnum(name.front())) return false;
    for (const char c : name) {
        if (!alnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

RetentionSettings::RetentionSettings()
    : classes{{"default", kDefaultRetentionClassDefault.count()},
              {"runs", kDefaultRetentionClassRuns.count()},
              {"scratch", kDefaultRetentionClassScratch.count()}} {}

bool RetentionSettings::Defines(std::string_view name) const {
    return name == kRetentionKeep || classes.find(std::string(name)) != classes.end();
}

std::optional<std::int64_t> RetentionSettings::Seconds(std::string_view name) const {
    const auto it = classes.find(std::string(name));
    if (it == classes.end()) return std::nullopt;
    return it->second;
}

std::string RetentionSettings::Describe() const {
    std::string out(kRetentionKeep);
    for (const auto& [name, seconds] : classes) {
        out += ", " + name + " (" + FormatRetentionDuration(seconds) + ")";
    }
    return out;
}

}  // namespace minimal::config
