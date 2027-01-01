// The repetition-guard plugin: when a streamed tail counts as a model stuck
// in a loop, what the stored text keeps of it, when a run of tool rounds
// does, and its config. The plugin's
// sources compile straight into the test binary.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "minimal/agent/host_registries.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/plugins/plugin_loader.hpp"
#include "repetition_guard.hpp"

using minimal::repetition_guard::MakeRepetitionGuardFactory;
using minimal::repetition_guard::ParseRepetitionConfig;
using minimal::repetition_guard::RepetitionConfig;
using minimal::repetition_guard::MakeRoundRepetitionGuardFactory;
using minimal::repetition_guard::RepetitionDetector;
using minimal::repetition_guard::RoundRepetitionDetector;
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
    CHECK(stop->code == minimal::repetition_guard::kRepeatedResponseCode);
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

namespace {

// A round as the loop hands it over; owns what the views point into.
struct Round {
    struct Call {
        std::string id;
        std::string name;
        nlohmann::json input;
        bool is_error = false;
        std::string result;
    };
    std::vector<Call> calls;

    std::vector<agent::RoundCall> View() const {
        std::vector<agent::RoundCall> out;
        for (const auto& call : calls) {
            out.push_back(
                agent::RoundCall{call.id, call.name, call.input, call.is_error, call.result});
        }
        return out;
    }
};

Round Bash(const std::string& command, const std::string& output, bool is_error = false) {
    return Round{{{"", "bash", {{"command", command}}, is_error, output}}};
}

// Rounds fed before the detector trips; 0 if it never does within `limit`.
std::size_t RoundsToTrip(RoundRepetitionDetector& detector, const Round& round,
                         std::size_t limit = 100) {
    for (std::size_t i = 1; i <= limit; ++i) {
        if (detector.Feed(round.View())) return i;
    }
    return 0;
}

}  // namespace

TEST_CASE("repetition: the same call and result trips after the configured rounds",
          "[repetition_guard][round]") {
    RoundRepetitionDetector detector{RepetitionConfig{}};
    CHECK(RoundsToTrip(detector, Bash("ls", "a b c")) ==
          minimal::repetition_guard::kDefaultMinRepeatedRounds);
}

TEST_CASE("repetition: the same failing call trips sooner", "[repetition_guard][round]") {
    RoundRepetitionDetector detector{RepetitionConfig{}};
    CHECK(RoundsToTrip(detector, Bash("lss", "command not found", /*is_error=*/true)) ==
          minimal::repetition_guard::kDefaultMinRepeatedFailedRounds);
    // One call failing among several that worked is not a failed round.
    RoundRepetitionDetector mixed{RepetitionConfig{}};
    Round round = Bash("ls", "a b c");
    round.calls.push_back({"", "read", {{"path", "x"}}, true, "no such file"});
    CHECK(RoundsToTrip(mixed, round) == minimal::repetition_guard::kDefaultMinRepeatedRounds);
}

TEST_CASE("repetition: polling that sees progress never trips", "[repetition_guard][round]") {
    RoundRepetitionDetector detector{RepetitionConfig{}};
    for (int i = 0; i < 200; ++i) {
        REQUIRE_FALSE(detector.Feed(Bash("tail -1 build.log", std::to_string(i) + "% done").View()));
    }
}

TEST_CASE("repetition: a different round in between starts the count over",
          "[repetition_guard][round]") {
    RepetitionConfig config;
    config.min_repeated_rounds = 3;
    RoundRepetitionDetector detector{config};
    const Round same = Bash("ls", "a");
    CHECK_FALSE(detector.Feed(same.View()));
    CHECK_FALSE(detector.Feed(same.View()));
    CHECK_FALSE(detector.Feed(Bash("pwd", "/").View()));
    CHECK_FALSE(detector.Feed(same.View()));
    CHECK_FALSE(detector.Feed(same.View()));
    CHECK(detector.Feed(same.View()) == 3u);
}

TEST_CASE("repetition: parallel calls are the same round in any order",
          "[repetition_guard][round]") {
    RepetitionConfig config;
    config.min_repeated_rounds = 2;
    RoundRepetitionDetector detector{config};
    Round forward = Bash("ls", "a");
    forward.calls.push_back({"", "read", {{"path", "x"}}, false, "text"});
    Round backward;
    backward.calls = {forward.calls[1], forward.calls[0]};
    CHECK_FALSE(detector.Feed(forward.View()));
    CHECK(detector.Feed(backward.View()) == 2u);
}

TEST_CASE("repetition: a call's input and its result both count", "[repetition_guard][round]") {
    RepetitionConfig config;
    config.min_repeated_rounds = 2;
    RoundRepetitionDetector input{config};
    CHECK_FALSE(input.Feed(Bash("ls a", "x").View()));
    CHECK_FALSE(input.Feed(Bash("ls b", "x").View()));
    RoundRepetitionDetector error{config};
    CHECK_FALSE(error.Feed(Bash("ls", "x").View()));
    CHECK_FALSE(error.Feed(Bash("ls", "x", /*is_error=*/true).View()));
}

TEST_CASE("repetition: an input with invalid UTF-8 is hashed, not thrown on",
          "[repetition_guard][round]") {
    RepetitionConfig config;
    config.min_repeated_rounds = 2;
    RoundRepetitionDetector detector{config};
    const Round round = Bash("echo \xff\xfe", "?");
    CHECK_FALSE(detector.Feed(round.View()));
    CHECK(detector.Feed(round.View()) == 2u);
}

TEST_CASE("repetition: the round guard stops with a reason naming the calls",
          "[repetition_guard][round]") {
    RepetitionConfig values;
    values.min_repeated_failed_rounds = 2;
    const auto config = std::make_shared<minimal::common::LiveValue<RepetitionConfig>>(values);
    auto guard = MakeRoundRepetitionGuardFactory(config)->Begin({"s1"});
    REQUIRE(guard != nullptr);
    Round round{{{"", "ask_user", nlohmann::json::object(), true, "questions required"},
                 {"", "ask_user", nlohmann::json::object(), true, "questions required"}}};
    CHECK_FALSE(guard->OnRound(round.View()));
    const auto stop = guard->OnRound(round.View());
    REQUIRE(stop.has_value());
    CHECK(stop->reason ==
          "the model made the same calls (ask_user) 2 rounds in a row and got the same errors "
          "each time (plugins.d/repetition-guard.json)");
    CHECK(stop->code == minimal::repetition_guard::kRepeatedRoundCode);
}

TEST_CASE("repetition: the reason says call or calls, result or results",
          "[repetition_guard][round]") {
    RepetitionConfig values;
    values.min_repeated_rounds = 2;
    const auto config = std::make_shared<minimal::common::LiveValue<RepetitionConfig>>(values);
    const auto stop_after_two = [&](const Round& round) {
        auto guard = MakeRoundRepetitionGuardFactory(config)->Begin({"s1"});
        (void)guard->OnRound(round.View());
        const auto stop = guard->OnRound(round.View());
        REQUIRE(stop.has_value());
        return stop->reason;
    };
    CHECK(stop_after_two(Bash("ls", "a")) ==
          "the model made the same call (bash) 2 rounds in a row and got the same result each "
          "time (plugins.d/repetition-guard.json)");
    // A failing call among ones that worked: results, and each name once.
    Round mixed = Bash("ls", "a");
    mixed.calls.push_back({"", "read", {{"path", "x"}}, true, "no such file"});
    mixed.calls.push_back({"", "bash", {{"command", "pwd"}}, false, "/"});
    CHECK(stop_after_two(mixed) ==
          "the model made the same calls (bash, read) 2 rounds in a row and got the same "
          "results each time (plugins.d/repetition-guard.json)");
}

TEST_CASE("repetition: a result naming its call's id still repeats", "[repetition_guard][round]") {
    // A capped result names its spill file after the call's id, which no two
    // calls share.
    RepetitionConfig config;
    config.min_repeated_rounds = 2;
    RoundRepetitionDetector detector{config};
    const auto capped = [](const std::string& id) {
        return Round{{{id, "bash", {{"command", "make"}}, false,
                       "head...[cut] The full output is saved at .minimal/out/" + id +
                           ".result.txt"}}};
    };
    CHECK_FALSE(detector.Feed(capped("tu_1").View()));
    CHECK(detector.Feed(capped("tu_2").View()) == 2u);
    // The id masks only itself: a different output still differs.
    RoundRepetitionDetector other{config};
    CHECK_FALSE(other.Feed(capped("tu_1").View()));
    Round changed = capped("tu_2");
    changed.calls[0].result += " (and more)";
    CHECK_FALSE(other.Feed(changed.View()));
}

TEST_CASE("repetition: the config reads the round thresholds and bounds them",
          "[repetition_guard][round]") {
    const auto defaults = ParseRepetitionConfig(nlohmann::json::object());
    CHECK(defaults.min_repeated_rounds == minimal::repetition_guard::kDefaultMinRepeatedRounds);
    CHECK(defaults.min_repeated_failed_rounds ==
          minimal::repetition_guard::kDefaultMinRepeatedFailedRounds);
    const auto set =
        ParseRepetitionConfig({{"min_repeated_rounds", 5}, {"min_repeated_failed_rounds", 3}});
    CHECK(set.min_repeated_rounds == 5);
    CHECK(set.min_repeated_failed_rounds == 3);
    CHECK_THROWS(ParseRepetitionConfig({{"min_repeated_rounds", 1}}));
    CHECK_THROWS(ParseRepetitionConfig({{"min_repeated_failed_rounds", 1}}));
}

namespace {

// The per-period walk RepeatingTailPeriod replaced: the reference its
// answers must match.
std::optional<std::size_t> NaiveTailPeriod(std::string_view text, const RepetitionConfig& config) {
    const std::size_t n = text.size();
    if (n < config.min_bytes) return std::nullopt;
    const std::size_t longest = std::min(config.max_period_bytes, n / config.min_repeats);
    for (std::size_t period = 1; period <= longest; ++period) {
        std::size_t run = 0;
        while (run + period < n && text[n - 1 - run] == text[n - 1 - run - period]) ++run;
        const std::size_t span = run + period;
        if (span >= period * config.min_repeats && span >= config.min_bytes) return period;
    }
    return std::nullopt;
}

}  // namespace

TEST_CASE("repetition: the tail period matches the per-period walk on every shape",
          "[repetition_guard]") {
    // Regression for the cost, checked by answer: the walk restarted per
    // period, so a long one-byte run just short of min_bytes cost every
    // period the whole run. The Z-function answers the same.
    RepetitionConfig config;
    config.min_repeats = 3;
    config.min_bytes = 64;
    config.max_period_bytes = 40;
    // Appended, not concatenated: GCC 13 at -O2 warns falsely on operator+
    // temporaries.
    const auto then = [](std::string text, std::string_view more) {
        text += more;
        return text;
    };
    std::vector<std::string> texts = {
        Repeat("=", 63), Repeat("=", 64), Repeat("ab", 40), then("x", Repeat("abc", 30)),
        then(Repeat("abcab", 20), "c"), Repeat(kLoop, 3), then(Repeat("aab", 21), "aa"),
        then(Repeat("abcdefghij", 7), "abcde"),
    };
    // A deterministic pseudo-random mix over a small alphabet, where runs of
    // every length occur.
    std::uint32_t state = 12345;
    for (int t = 0; t < 200; ++t) {
        std::string text;
        const std::size_t size = 64 + static_cast<std::size_t>(t) * 3;
        for (std::size_t i = 0; i < size; ++i) {
            state = state * 1103515245u + 12345u;
            text += static_cast<char>('a' + (state >> 16) % 3);
        }
        // Half of them end in a planted loop.
        if (t % 2 == 0) text += Repeat(text.substr(0, 1 + static_cast<std::size_t>(t) % 30), 5);
        texts.push_back(std::move(text));
    }
    for (const auto& text : texts) {
        CAPTURE(text);
        CHECK(minimal::repetition_guard::RepeatingTailPeriod(text, config) ==
              NaiveTailPeriod(text, config));
    }
    // At the defaults, texts past min_bytes: runs just short of and at it,
    // and loops of many periods around the default repeat count.
    std::vector<std::string> long_texts = {
        Repeat("=", minimal::repetition_guard::kDefaultMinBytes - 1),
        Repeat("=", minimal::repetition_guard::kDefaultMinBytes),
        then(Repeat("ab", 700), Repeat("=", minimal::repetition_guard::kDefaultMinBytes - 1)),
        Repeat(kLoop, 40),
    };
    for (std::size_t period : {1u, 7u, 64u, 300u, 1024u, 1025u}) {
        for (std::size_t repeats : {7u, 8u, 9u}) {
            std::string text;
            for (std::size_t i = 0; i < 2500; ++i) {
                state = state * 1103515245u + 12345u;
                text += static_cast<char>('a' + (state >> 16) % 26);
            }
            long_texts.push_back(then(text, Repeat(text.substr(0, period), repeats)));
        }
    }
    for (const auto& text : long_texts) {
        CAPTURE(text.size());
        CHECK(RepeatingTailPeriod(text) == NaiveTailPeriod(text, RepetitionConfig{}));
    }
    // Not vacuous: some of them trip at the defaults.
    CHECK(RepeatingTailPeriod(long_texts[1]) == 1u);
    CHECK(RepeatingTailPeriod(Repeat(kLoop, 40)).has_value());
}

TEST_CASE("repetition: only the spill file name is masked, not the bare id",
          "[repetition_guard][round]") {
    // Regression: every occurrence of the id was masked, so with a short id
    // results differing only in it hashed the same.
    RepetitionConfig config;
    config.min_repeated_rounds = 2;
    RoundRepetitionDetector detector{config};
    const auto with_id = [](const std::string& id, const std::string& result) {
        return Round{{{id, "bash", {{"command", "cat n"}}, false, result}}};
    };
    CHECK_FALSE(detector.Feed(with_id("1", "count 1").View()));
    CHECK_FALSE(detector.Feed(with_id("2", "count 2").View()));
}

TEST_CASE("repetition: min_bytes has a floor", "[repetition_guard]") {
    CHECK_THROWS(ParseRepetitionConfig({{"min_bytes", 1}}));
    CHECK_THROWS(ParseRepetitionConfig(
        {{"min_bytes", static_cast<std::int64_t>(minimal::repetition_guard::kMinBytesFloor) - 1}}));
    CHECK(ParseRepetitionConfig(
              {{"min_bytes", static_cast<std::int64_t>(minimal::repetition_guard::kMinBytesFloor)}})
              .min_bytes == minimal::repetition_guard::kMinBytesFloor);
}
