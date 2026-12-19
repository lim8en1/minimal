// minimal/common/units.hpp's percentages: exact, and defined at any int64
// operand (a context window comes from config or a remote catalog, unbounded).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>

#include "minimal/common/units.hpp"

using minimal::common::AsPercent;
using minimal::common::PercentOf;

TEST_CASE("PercentOf and AsPercent round toward zero", "[units]") {
    CHECK(PercentOf(200'000, 80) == 160'000);
    CHECK(PercentOf(199, 50) == 99);
    CHECK(PercentOf(-199, 50) == -99);
    CHECK(AsPercent(1, 3) == 33);
    CHECK(AsPercent(150, 100) == 150);
}

TEST_CASE("PercentOf and AsPercent do not overflow at the int64 edge",
          "[units][regression]") {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    // total * percent used to overflow int64 (undefined behaviour) here.
    CHECK(PercentOf(kMax, 50) == kMax / 2);
    CHECK(PercentOf(kMax, 100) == kMax);
    CHECK(AsPercent(kMax / 2, kMax) == 49);
    CHECK(AsPercent(kMax, 1) == kMax);   // saturates: the true value is not an int64
}
