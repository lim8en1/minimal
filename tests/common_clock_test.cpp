// minimal/common/clock.hpp's unit conversions, and the client's one duration
// format built on std::chrono (minimal/client/sdk/tool_status.hpp).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <ctime>
#include <limits>

#include "minimal/client/sdk/tool_status.hpp"
#include "minimal/common/clock.hpp"

using minimal::common::MillisToSeconds;
using minimal::common::SecondsToMillis;
using minimal::common::UnixMillisToTimeT;

TEST_CASE("MillisToSeconds truncates; SecondsToMillis is exact", "[clock]") {
    CHECK(MillisToSeconds(0) == 0);
    CHECK(MillisToSeconds(999) == 0);
    CHECK(MillisToSeconds(1500) == 1);
    CHECK(SecondsToMillis(90) == 90'000);
    // The bash tool's overflow guard: the largest second count whose ms value
    // still fits.
    const auto max_seconds = MillisToSeconds(std::numeric_limits<std::int64_t>::max());
    CHECK(SecondsToMillis(max_seconds) <= std::numeric_limits<std::int64_t>::max());
}

TEST_CASE("SecondsToMillis saturates instead of overflowing", "[clock][regression]") {
    // The multiply was unchecked: INT64_MAX seconds wrapped (UB), to a
    // negative deadline.
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    CHECK(SecondsToMillis(kMax) == kMax);
    CHECK(SecondsToMillis(MillisToSeconds(kMax) + 1) == kMax);
    CHECK(SecondsToMillis(kMin) == kMin);
    CHECK(SecondsToMillis(-90) == -90'000);
    static_assert(SecondsToMillis(kMax) == kMax);  // still constexpr
}

TEST_CASE("UnixMillisToTimeT drops the sub-second part", "[clock]") {
    CHECK(UnixMillisToTimeT(0) == 0);
    CHECK(UnixMillisToTimeT(1'700'000'000'999) == static_cast<std::time_t>(1'700'000'000));
}

TEST_CASE("UnixMillisToTimeT holds for any int64, however corrupt the record",
          "[clock][regression]") {
    // Scaling ms up to system_clock's ticks overflowed (UB) past ~year 2262.
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    CHECK(UnixMillisToTimeT(kMax) == static_cast<std::time_t>(kMax / 1000));
    CHECK(UnixMillisToTimeT(kMin) == static_cast<std::time_t>(kMin / 1000));
    CHECK(UnixMillisToTimeT(-1500) == static_cast<std::time_t>(-1));
}

TEST_CASE("FormatDuration: ms, tenths of a second, then minutes and seconds", "[clock]") {
    using minimal::client::FormatDuration;
    CHECK(FormatDuration(850) == "850ms");
    CHECK(FormatDuration(3'449) == "3.4s");
    CHECK(FormatDuration(59'999) == "59.9s");
    CHECK(FormatDuration(125'000) == "2m 5s");
    // The -1 "unknown" sentinel and clock skew read as no time, not "-1ms".
    CHECK(FormatDuration(-1).empty());
    CHECK(FormatDuration(-1'500).empty());
    CHECK(FormatDuration(0) == "0ms");
}
