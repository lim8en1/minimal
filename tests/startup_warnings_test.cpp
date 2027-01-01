// The TUI's startup warnings reach the terminal (startup_warnings.hpp): what
// shared code logs at warn+ while the TUI starts is held and printed to
// stderr before the screen is taken, instead of reaching only the log file.

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spdlog/logger.h>
#include <spdlog/spdlog.h>

#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/startup_warnings.hpp"
#include "minimal/client/ui_policy.hpp"
#include "log_capture.hpp"

namespace {

// What Release wrote, read back from a temporary file.
std::string Released(minimal::client::StartupWarningSink& sink) {
    std::FILE* out = std::tmpfile();
    REQUIRE(out != nullptr);
    sink.Release(out);
    std::rewind(out);
    std::string text;
    char buffer[256];
    while (std::fgets(buffer, sizeof buffer, out) != nullptr) text += buffer;
    std::fclose(out);
    return text;
}

}  // namespace

TEST_CASE("the startup sink holds warn+ lines until released, then nothing",
          "[startup_warnings]") {
    auto sink = std::make_shared<minimal::client::StartupWarningSink>();
    spdlog::logger logger("startup-test", sink);
    logger.set_level(spdlog::level::trace);
    logger.info("an info line");
    logger.warn("a theme section names no plugin");
    logger.error("a plugin file failed");

    const std::string text = Released(*sink);
    CHECK(text ==
          "minimal: warning: a theme section names no plugin\n"
          "minimal: error: a plugin file failed\n");

    // Released: the hold is over, whatever is logged later.
    logger.warn("after the screen is taken");
    CHECK(Released(*sink).empty());
}

TEST_CASE("the startup sink counts the lines past its cap", "[startup_warnings]") {
    auto sink = std::make_shared<minimal::client::StartupWarningSink>();
    spdlog::logger logger("startup-cap-test", sink);
    for (std::size_t i = 0; i < minimal::client::kStartupWarningsHeld + 3; ++i) {
        logger.warn("warning {}", i);
    }
    const std::string text = Released(*sink);
    CHECK(text.find("minimal: warning: warning 0\n") != std::string::npos);
    CHECK(text.find("minimal: 3 more startup warnings or errors not shown (the client log has them)\n") != std::string::npos);
}

TEST_CASE("a theme's section warning reaches the startup sink", "[startup_warnings][theme]") {
    // The case that reached only the log: a theme section naming no loaded
    // client plugin, logged through the default logger while the TUI starts.
    // On the test main's hub (log_capture.hpp), as HoldStartupWarnings puts
    // it on the default logger in the binary.
    auto sink = std::make_shared<minimal::client::StartupWarningSink>();
    minimal::testing::LogCaptureHub()->add_sink(sink);
    const std::vector<std::string> loaded = {"chat-view"};
    (void)minimal::client::Theme::Parse(
        R"({"name": "t", "colors": {}, "sections": {"gone-plugin": {"accent": "#ffffff"}}})",
        minimal::client::ColorDepth::Truecolor, &loaded);
    minimal::testing::LogCaptureHub()->remove_sink(sink);
    CHECK(Released(*sink).find("minimal: warning: theme 't': section 'gone-plugin' names no "
                               "loaded client plugin") != std::string::npos);
}
