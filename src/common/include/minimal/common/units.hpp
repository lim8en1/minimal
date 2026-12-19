#pragma once

// Binary byte multiples, and percentages. A size is written as `count * unit`
// (`64 * kMiB`):
// the count is the judgment call (policy, ARCHITECTURE.md "Policy
// constants"), the unit is a fact. Durations use std::chrono, never a bare
// 1000 or 3600.

#include <cstddef>
#include <cstdint>
#include <limits>

// NOLINTBEGIN(readability-magic-numbers) -- the units themselves.

namespace minimal::common {

inline constexpr std::size_t kKiB = std::size_t{1} << 10;
inline constexpr std::size_t kMiB = std::size_t{1} << 20;
inline constexpr std::size_t kGiB = std::size_t{1} << 30;

// The whole, in percent: the upper bound of a percentage setting.
inline constexpr int kWholePercent = 100;

namespace units_detail {

// The product is formed in 128 bits and the result saturates at int64's
// range: the operands can come from config or a remote model catalog
// (context_window_tokens has no upper bound), and an int64 product past
// ~9.2e16 tokens would be signed overflow -- undefined behaviour, not just a
// wrong number.
constexpr std::int64_t SaturateInt64(__int128 value) {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    if (value > kMax) return kMax;
    if (value < kMin) return kMin;
    return static_cast<std::int64_t>(value);
}

}  // namespace units_detail

// `percent` percent of `total`, rounding toward zero.
constexpr std::int64_t PercentOf(std::int64_t total, std::int64_t percent) {
    return units_detail::SaturateInt64(static_cast<__int128>(total) * percent / 100);
}

// `part` as a percentage of `total` (> 0), rounding toward zero.
constexpr std::int64_t AsPercent(std::int64_t part, std::int64_t total) {
    return units_detail::SaturateInt64(static_cast<__int128>(part) * 100 / total);
}

}  // namespace minimal::common

// NOLINTEND(readability-magic-numbers)
