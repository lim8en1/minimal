// The server's startup bound (startup_deadline.hpp): fires when startup never
// finishes, never once it did.

#include <atomic>
#include <chrono>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "minimal/startup/startup_deadline.hpp"

using namespace std::chrono_literals;
using minimal::startup::StartupDeadline;

TEST_CASE("a startup that never finishes runs the expiry", "[startup_deadline]") {
    std::atomic<bool> expired{false};
    StartupDeadline deadline(20ms, [&expired] { expired = true; });
    for (int i = 0; i < 200 && !expired; ++i) std::this_thread::sleep_for(5ms);
    CHECK(expired);
}

TEST_CASE("a disarmed deadline never expires", "[startup_deadline]") {
    std::atomic<bool> expired{false};
    {
        StartupDeadline deadline(50ms, [&expired] { expired = true; });
        deadline.Disarm();
        std::this_thread::sleep_for(100ms);
    }
    CHECK_FALSE(expired);
}

TEST_CASE("leaving scope before the deadline disarms it, without waiting it out",
          "[startup_deadline]") {
    std::atomic<bool> expired{false};
    const auto started = std::chrono::steady_clock::now();
    { StartupDeadline deadline(10s, [&expired] { expired = true; }); }
    CHECK(std::chrono::steady_clock::now() - started < 5s);
    CHECK_FALSE(expired);
}
