// The repetition-guard plugin: when a streamed tail counts as a model stuck
// in a loop, what the stored text keeps of it, and its config. The plugin's
// sources compile straight into the test binary.

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>

#include <nlohmann/json.hpp>

#include "minimal/agent/host_registries.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "repetition_guard.hpp"

using minimal::repetition_guard::MakeRepetitionGuardFactory;
using minimal::repetition_guard::ParseRepetitionConfig;
using minimal::repetition_guard::RepetitionConfig;
using minimal::repetition_guard::RepetitionDetector;
using minimal::repetition_guard::TrimRepeatingTail;
namespace agent = minimal::agent;

namespace {

std::optional<std::size_t> RepeatingTailPeriod(std::string_view text) {
    return minimal::repetition_guard::RepeatingTailPeriod(text, RepetitionConfig{});
}

std::string Repeat(const std::string& block, std::size_t times) {
    std::string out;
    for (std::size_t i = 0; i < times; ++i) out += block;
    return out;
}

// The loop a model was actually caught in.
const std::string kLoop =
    "Let me issue the call.\n\nLet me run.\n\nLet me do it.\n\nLet me issue.\n\nLet me run.\n\n";

}  // namespace

TEST_CASE("repetition: a looping tail trips, with the loop's period", "[repetition_guard]") {
    const std::string text = "Here is the plan.\n\n" + Repeat(kLoop, 40);
    const auto period = RepeatingTailPeriod(text);
    REQUIRE(period.has_value());
    CHECK(*period == kLoop.size());
}

TEST_CASE("repetition: a refrain too short or too rare does not trip", "[repetition_guard]") {
    // Under the byte floor, however many cycles.
    CHECK_FALSE(RepeatingTailPeriod(Repeat("=", minimal::repetition_guard::kDefaultMinBytes - 1)));
    // Long, but fewer cycles than the threshold.
    const std::string paragraph(900, 'x');
    std::string few;
    for (int i = 0; i < 3; ++i) few += paragraph + std::to_string(i);
    CHECK_FALSE(RepeatingTailPeriod(few + few));
    // Ordinary prose.
    std::string prose;
    for (int i = 0; i < 200; ++i) prose += "line " + std::to_string(i) + " of the answer\n";
    CHECK_FALSE(RepeatingTailPeriod(prose));
}

TEST_CASE("repetition: the detector trips on streamed deltas", "[repetition_guard]") {
    RepetitionDetector guard{RepetitionConfig{}};
    CHECK_FALSE(guard.Feed("Sure, starting now.\n\n"));
    std::optional<std::size_t> period;
    // Small deltas, as a provider streams them.
    for (int cycle = 0; cycle < 60 && !period; ++cycle) {
        for (std::size_t at = 0; at < kLoop.size() && !period; at += 5) {
            period = guard.Feed(kLoop.substr(at, 5));
        }
    }
    REQUIRE(period.has_value());
    CHECK(*period == kLoop.size());
}

TEST_CASE("repetition: a long varied stream never trips", "[repetition_guard]") {
    RepetitionDetector guard{RepetitionConfig{}};
    for (int i = 0; i < 5000; ++i) {
        REQUIRE_FALSE(guard.Feed("token" + std::to_string(i) + " "));
    }
}

TEST_CASE("repetition: the trim keeps the text before the loop and one cycle",
          "[repetition_guard]") {
    std::string text = "Here is the plan.\n\n" + Repeat(kLoop, 40) + "Let me";
    TrimRepeatingTail(text, kLoop.size());
    CHECK(text.starts_with("Here is the plan.\n\n"));
    CHECK(text.size() < std::string("Here is the plan.\n\n").size() + 2 * kLoop.size());
    CHECK(text.find("Let me issue the call.") != std::string::npos);
}

TEST_CASE("repetition: the stream guard stops with a reason and a trim, per channel",
          "[repetition_guard]") {
    const auto config =
        std::make_shared<minimal::common::LiveValue<RepetitionConfig>>(RepetitionConfig{});
    auto guard = MakeRepetitionGuardFactory(config)->Begin({"s1", "p/m"});
    REQUIRE(guard != nullptr);
    // A loop in the thinking does not leak into the text's detector.
    std::optional<agent::StreamStop> stop;
    for (int i = 0; i < 60 && !stop; ++i) {
        stop = guard->OnDelta(agent::StreamChannel::kThinking, kLoop);
        if (!stop) {
            REQUIRE_FALSE(guard->OnDelta(agent::StreamChannel::kText, "x" + std::to_string(i)));
        }
    }
    REQUIRE(stop.has_value());
    CHECK(stop->reason.find("thinking") != std::string::npos);
    REQUIRE(stop->trim);
    std::string text = "intro " + Repeat(kLoop, 20);
    stop->trim(text);
    CHECK(text.size() < 6 + 2 * kLoop.size());
}

TEST_CASE("repetition: the config reads its thresholds and bounds them", "[repetition_guard]") {
    const auto defaults = ParseRepetitionConfig(nlohmann::json::object());
    CHECK(defaults.min_repeats == minimal::repetition_guard::kDefaultMinRepeats);
    const auto set = ParseRepetitionConfig(
        {{"min_repeats", 4}, {"min_bytes", 100}, {"max_period_bytes", 64}});
    CHECK(set.min_repeats == 4);
    CHECK(set.min_bytes == 100);
    CHECK(set.max_period_bytes == 64);
    // A lower threshold trips on what the default lets through.
    CHECK(minimal::repetition_guard::RepeatingTailPeriod(Repeat("abcdefgh", 20), set) == 8u);
    CHECK_FALSE(RepeatingTailPeriod(Repeat("abcdefgh", 20)));
    CHECK_THROWS(ParseRepetitionConfig({{"min_repeats", 1}}));
    CHECK_THROWS(ParseRepetitionConfig({{"max_period_bytes", 1 << 20}}));
    CHECK_THROWS(ParseRepetitionConfig({{"unknown", true}}));
    // The detector's buffer is max(min_bytes, max_period_bytes * min_repeats)
    // twice over: neither factor may grow it without bound.
    CHECK_THROWS(ParseRepetitionConfig({{"min_bytes", 500000000}}));
    CHECK_THROWS(ParseRepetitionConfig({{"min_repeats", 1000000}}));
    const auto ceilings = ParseRepetitionConfig(
        {{"min_repeats", minimal::repetition_guard::kMinRepeatsCeiling},
         {"min_bytes", minimal::repetition_guard::kMinBytesCeiling}});
    CHECK(ceilings.min_repeats == minimal::repetition_guard::kMinRepeatsCeiling);
    CHECK(ceilings.min_bytes == minimal::repetition_guard::kMinBytesCeiling);
}

TEST_CASE("repetition: the built plugin registers its guard and reconfigures it live",
          "[repetition_guard][plugin]") {
    agent::StreamGuardRegistry guards(minimal::common::DefaultLogger());
    minimal::plugins::PluginLoader loader{minimal::plugins::HostRegistries{.stream_guards = &guards}};
    minimal::common::PluginFileCandidate candidate;
    candidate.file = std::filesystem::path(MINIMAL_BUNDLED_SERVER_PLUGIN_DIR) /
                     "repetition-guard" / "repetition-guard.so";
    candidate.provenance = minimal::common::PluginProvenance::Bundled;
    candidate.enabled = true;
    candidate.config = {{"min_repeats", 4}, {"min_bytes", 100}, {"max_period_bytes", 64}};
    const auto records = loader.LoadAll({candidate});
    REQUIRE(records.size() == 1);
    INFO(records.front().error);
    REQUIRE(records.front().error.empty());
    CHECK(guards.CountOwnedBy("repetition-guard") == 1);

    // Trips on what the configured (lower) thresholds catch.
    const auto trips = [&guards] {
        auto set = guards.Begin({"s-1", "m"});
        return set.OnDelta(agent::StreamChannel::kText, Repeat("abcdefgh", 40)).has_value();
    };
    CHECK(trips());

    // Live: the next response reads the new values; a bad config is refused
    // and keeps the old ones.
    const auto reconfigure = records.front().config.reconfigure;
    REQUIRE(reconfigure != nullptr);
    std::string error;
    CHECK(reconfigure(nlohmann::json::object(), error));   // back to the defaults
    CHECK_FALSE(trips());
    CHECK_FALSE(reconfigure({{"min_bytes", 0}}, error));
    CHECK_FALSE(error.empty());
    CHECK_FALSE(trips());
}
