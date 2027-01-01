#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <fstream>
#include <stdexcept>

#include "minimal/common/policy.hpp"
#include "minimal/config/policy.hpp"
#include "minimal/config/settings_config.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal::config;

TEST_CASE("ParseSettingsConfig: empty doc yields every documented default", "[settings_config]") {
    auto config = ParseSettingsConfig(nlohmann::json::object());

    CHECK(config.default_agent_preset.empty());
    CHECK(config.default_model.empty());
    CHECK(config.compaction.auto_compact == true);
    CHECK(config.compaction.context_compaction_trigger.kind ==
          CompactionTriggerSettings::Kind::Never);
    CHECK(config.compaction.compaction_keep_recent_tokens == 0);
    CHECK(config.sessions.scrollback_page_size == 0);
    CHECK(config.compaction.compaction_strategy == "summarize");
    CHECK(config.tools_view.stdout_buffer_lines == 100);
    CHECK(config.session_db_path.empty());
    CHECK(config.logging.level == "info");
    CHECK(config.logging.max_size_mb == 10);
    CHECK(config.logging.max_files == 5);
}

TEST_CASE("ParseSettingsConfig: top-level fields overridable individually", "[settings_config]") {
    nlohmann::json doc = {{"default_agent_preset", "build"},
                           {"default_model", "openai-main"},
                           {"session_db_path", "/data/sessions.db"}};

    auto config = ParseSettingsConfig(doc);
    CHECK(config.default_agent_preset == "build");
    CHECK(config.default_model == "openai-main");
    CHECK(config.session_db_path == "/data/sessions.db");
}

TEST_CASE("ParseSettingsConfig: compaction settings overridable", "[settings_config]") {
    nlohmann::json doc = {{"compaction",
                             {{"auto_compact", false},
                              {"context_compaction_trigger", {{"tokens", 100000}}},
                              {"compaction_keep_recent_tokens", 20000},
                              {"compaction_strategy", "drop-oldest"}}},
                          {"sessions", {{"scrollback_page_size", 50}}}};

    auto config = ParseSettingsConfig(doc);
    CHECK(config.compaction.auto_compact == false);
    CHECK(config.compaction.context_compaction_trigger.kind ==
          CompactionTriggerSettings::Kind::FixedTokens);
    CHECK(config.compaction.context_compaction_trigger.tokens == 100000);
    CHECK(config.compaction.compaction_keep_recent_tokens == 20000);
    CHECK(config.compaction.compaction_strategy == "drop-oldest");
    CHECK(config.sessions.scrollback_page_size == 50);
    // It pages transcripts, not compaction: not a compaction key.
    CHECK_THROWS_WITH(ParseSettingsConfig({{"compaction", {{"scrollback_page_size", 50}}}}),
                      Catch::Matchers::ContainsSubstring("compaction.scrollback_page_size") &&
                          Catch::Matchers::ContainsSubstring("unknown field"));
    CHECK_THROWS(ParseSettingsConfig({{"sessions", {{"scrollback_page_size", -1}}}}));
}

TEST_CASE("ParseSettingsConfig: tokens.counter defaults to the estimate, \"\" counts nothing",
          "[settings_config][tokens]") {
    CHECK(ParseSettingsConfig(nlohmann::json::object()).tokens.counter == "estimate");
    CHECK(ParseSettingsConfig({{"tokens", {{"counter", "anthropic"}}}}).tokens.counter ==
          "anthropic");
    CHECK(ParseSettingsConfig({{"tokens", {{"counter", ""}}}}).tokens.counter.empty());
    CHECK_THROWS_WITH(ParseSettingsConfig({{"tokens", {{"count", "x"}}}}),
                      Catch::Matchers::ContainsSubstring("tokens.count") &&
                          Catch::Matchers::ContainsSubstring("unknown field"));
}

TEST_CASE("ParseSettingsConfig: compaction.estimate_zero_usage is refused, naming the migration",
          "[settings_config][tokens]") {
    CHECK_THROWS_WITH(
        ParseSettingsConfig({{"compaction", {{"estimate_zero_usage", false}}}}),
        Catch::Matchers::ContainsSubstring("compaction.estimate_zero_usage") &&
            Catch::Matchers::ContainsSubstring("tokens.counter") &&
            Catch::Matchers::ContainsSubstring("--migrate-config"));
}

TEST_CASE("ParseSettingsConfig: the memory section is refused, naming the migration",
          "[settings_config]") {
    CHECK_THROWS_WITH(ParseSettingsConfig({{"memory", {{"auto_compact", false}}}}),
                      Catch::Matchers::ContainsSubstring("settings.json: memory") &&
                          Catch::Matchers::ContainsSubstring("renamed compaction") &&
                          Catch::Matchers::ContainsSubstring("--migrate-config"));
}

TEST_CASE("ParseSettingsConfig: compaction trigger is a one-of strategy choice",
          "[settings_config]") {
    SECTION("percent of the provider's context window") {
        const auto config = ParseSettingsConfig(
            {{"compaction", {{"context_compaction_trigger", {{"percent", 80}}}}}});
        CHECK(config.compaction.context_compaction_trigger.kind ==
              CompactionTriggerSettings::Kind::PercentOfWindow);
        CHECK(config.compaction.context_compaction_trigger.percent == 80);
    }
    SECTION("fixed token budget") {
        const auto config = ParseSettingsConfig(
            {{"compaction", {{"context_compaction_trigger", {{"tokens", 120000}}}}}});
        CHECK(config.compaction.context_compaction_trigger.kind ==
              CompactionTriggerSettings::Kind::FixedTokens);
        CHECK(config.compaction.context_compaction_trigger.tokens == 120000);
    }
    SECTION("buffer below the context window") {
        const auto config = ParseSettingsConfig(
            {{"compaction", {{"context_compaction_trigger", {{"buffer_tokens", 16000}}}}}});
        CHECK(config.compaction.context_compaction_trigger.kind ==
              CompactionTriggerSettings::Kind::WindowBuffer);
        CHECK(config.compaction.context_compaction_trigger.buffer_tokens == 16000);
    }
    SECTION("more than one strategy key is an error") {
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger",
                                           {{"percent", 80}, {"tokens", 120000}}}}}}),
                        std::runtime_error);
    }
    SECTION("an unknown key is an error, not a silent no-op") {
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger", {{"percnet", 80}}}}}}),
                        std::runtime_error);
    }
    SECTION("a non-object trigger is an error") {
        CHECK_THROWS_AS(ParseSettingsConfig({{"compaction", {{"context_compaction_trigger", 80}}}}),
                        std::runtime_error);
    }
    SECTION("out-of-range values are errors") {
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger", {{"percent", 0}}}}}}),
                        std::runtime_error);
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger", {{"percent", 101}}}}}}),
                        std::runtime_error);
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger", {{"tokens", 0}}}}}}),
                        std::runtime_error);
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger",
                                           {{"buffer_tokens", -1}}}}}}),
                        std::runtime_error);
        CHECK_THROWS_AS(ParseSettingsConfig(
                            {{"compaction", {{"context_compaction_trigger",
                                           {{"percent", "eighty"}}}}}}),
                        std::runtime_error);
    }
}

TEST_CASE("ParseSettingsConfig: context_compaction_trigger_tokens is an unknown field",
          "[settings_config]") {
    CHECK_THROWS_WITH(
        ParseSettingsConfig({{"compaction", {{"context_compaction_trigger_tokens", 100000}}}}),
        Catch::Matchers::ContainsSubstring(
            "settings.json: compaction.context_compaction_trigger_tokens: unknown field"));
}

TEST_CASE("ParseSettingsConfig: negative compaction_keep_recent_tokens is fatal",
          "[settings_config]") {
    CHECK_THROWS_AS(
        ParseSettingsConfig({{"compaction", {{"compaction_keep_recent_tokens", -1}}}}),
        std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: the tools section is strict", "[settings_config]") {
    // Tool plugins take their knobs from plugins.json, not from here: a
    // tools.bash slice is an unknown field, not a silently ignored one.
    CHECK_THROWS_WITH(
        ParseSettingsConfig({{"tools", {{"bash", {{"timeout_ms", 5000}}}}}}),
        Catch::Matchers::ContainsSubstring("settings.json: tools.bash: unknown field"));
}

TEST_CASE("ParseSettingsConfig: unknown and wrong-shaped keys are named", "[settings_config]") {
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(ParseSettingsConfig({{"defualt_model", "x"}}),
                      ContainsSubstring("settings.json: defualt_model: unknown field"));
    CHECK_THROWS_WITH(ParseSettingsConfig({{"compaction", "oops"}}),
                      ContainsSubstring("settings.json: compaction: must be an object"));
    CHECK_THROWS_WITH(ParseSettingsConfig({{"logging", {{"level", "verbose"}}}}),
                      ContainsSubstring("settings.json: logging.level: must be one of"));
    CHECK_NOTHROW(ParseSettingsConfig({{"// comment", "allowed"}}));
}

TEST_CASE("ParseSettingsConfig: max_parallel_tool_calls defaults to 4, must be positive",
          "[settings_config]") {
    auto config = ParseSettingsConfig(nlohmann::json::object());
    CHECK(config.tools.max_parallel_tool_calls == 4);

    auto overridden = ParseSettingsConfig(
        nlohmann::json{{"tools", {{"max_parallel_tool_calls", 1}}}});
    CHECK(overridden.tools.max_parallel_tool_calls == 1);

    CHECK_THROWS_AS(ParseSettingsConfig(
                        nlohmann::json{{"tools", {{"max_parallel_tool_calls", 0}}}}),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseSettingsConfig(
                        nlohmann::json{{"tools", {{"max_parallel_tool_calls", -2}}}}),
                    std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: max_result_bytes defaults to 256 KiB, must not be negative",
         "[settings_config]") {
    auto config = ParseSettingsConfig(nlohmann::json::object());
    CHECK(config.tools.max_result_bytes == 256 * 1024);

    auto overridden =
        ParseSettingsConfig(nlohmann::json{{"tools", {{"max_result_bytes", 4096}}}});
    CHECK(overridden.tools.max_result_bytes == 4096);

    // 0 is a legal "disabled" value, unlike max_parallel_tool_calls.
    auto disabled =
        ParseSettingsConfig(nlohmann::json{{"tools", {{"max_result_bytes", 0}}}});
    CHECK(disabled.tools.max_result_bytes == 0);

    CHECK_THROWS_AS(ParseSettingsConfig(
                        nlohmann::json{{"tools", {{"max_result_bytes", -1}}}}),
                    std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: max_result_window_percent defaults to 10, 0..100",
         "[settings_config]") {
    CHECK(ParseSettingsConfig(nlohmann::json::object()).tools.max_result_window_percent == 10);
    CHECK(ParseSettingsConfig(nlohmann::json{{"tools", {{"max_result_window_percent", 0}}}})
              .tools.max_result_window_percent == 0);
    CHECK_THROWS_AS(ParseSettingsConfig(
                        nlohmann::json{{"tools", {{"max_result_window_percent", 101}}}}),
                    std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: tools.auto_detach_s and tools.max_runtime_s",
          "[settings_config]") {
    // The operator's limits on a call's work: a 2-minute foreground wait
    // before it moves to the background, and a 48-hour cap on the whole run.
    const auto defaults = ParseSettingsConfig(nlohmann::json::object()).tools;
    CHECK(defaults.auto_detach == std::chrono::minutes(2));
    CHECK(defaults.max_runtime == std::chrono::hours(48));

    const auto set = ParseSettingsConfig(
                         nlohmann::json{{"tools", {{"auto_detach_s", 30}, {"max_runtime_s", 3600}}}})
                         .tools;
    CHECK(set.auto_detach == std::chrono::seconds(30));
    CHECK(set.max_runtime == std::chrono::hours(1));
    // 0 switches either off: never move, no cap.
    const auto off = ParseSettingsConfig(
                         nlohmann::json{{"tools", {{"auto_detach_s", 0}, {"max_runtime_s", 0}}}})
                         .tools;
    CHECK(off.auto_detach == std::chrono::seconds::zero());
    CHECK(off.max_runtime == std::chrono::seconds::zero());
    CHECK_THROWS_AS(ParseSettingsConfig(nlohmann::json{{"tools", {{"auto_detach_s", -1}}}}),
                    std::runtime_error);
    CHECK_THROWS_AS(ParseSettingsConfig(nlohmann::json{{"tools", {{"max_runtime_s", "2d"}}}}),
                    std::runtime_error);
    // Past where a deadline built from it stays representable: refused,
    // never wrapped into an immediate kill.
    CHECK_THROWS_AS(
        ParseSettingsConfig(nlohmann::json{{"tools", {{"max_runtime_s", 9223372036854775807LL}}}}),
        std::runtime_error);
    // The sessions durations are bounded the same way.
    for (const char* key : {"detached_idle_ttl_seconds", "unattended_prompt_timeout_seconds",
                            "initial_attach_guard_seconds"}) {
        CAPTURE(key);
        CHECK_THROWS_AS(
            ParseSettingsConfig(nlohmann::json{{"sessions", {{key, 9223372036854775807LL}}}}),
            std::runtime_error);
    }
    // The keys it replaced are not read under another name.
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json{{"tools", {{"timeout_s", 60}}}}),
                      Catch::Matchers::ContainsSubstring("timeout_s: unknown field"));
}

TEST_CASE("ParseSettingsConfig: max_display_bytes defaults to 128 KiB, must not be negative",
         "[settings_config]") {
    CHECK(ParseSettingsConfig(nlohmann::json::object()).tools.max_display_bytes == 128 * 1024);
    CHECK(ParseSettingsConfig(nlohmann::json{{"tools", {{"max_display_bytes", 0}}}})
              .tools.max_display_bytes == 0);
    CHECK_THROWS_AS(ParseSettingsConfig(
                        nlohmann::json{{"tools", {{"max_display_bytes", -1}}}}),
                    std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: tools_view and logging overridable", "[settings_config]") {
    nlohmann::json doc = {{"tools_view", {{"stdout_buffer_lines", 250}}},
                           {"logging", {{"level", "debug"}, {"path", "/var/log/minimal.log"},
                                        {"max_size_mb", 50}, {"max_files", 3}}}};

    auto config = ParseSettingsConfig(doc);
    CHECK(config.tools_view.stdout_buffer_lines == 250);
    CHECK(config.logging.level == "debug");
    CHECK(config.logging.path == "/var/log/minimal.log");
    CHECK(config.logging.max_size_mb == 50);
    CHECK(config.logging.max_files == 3);
}

TEST_CASE("ParseSettingsConfig: logging.max_files stops at the rotation bound",
          "[settings_config][regression]") {
    // spdlog renames every kept file per rotation and refuses a count past
    // its own limit -- read as "cannot open logging.path".
    CHECK(ParseSettingsConfig({{"logging", {{"max_files", minimal::common::kMaxLogMaxFiles}}}})
              .logging.max_files == minimal::common::kMaxLogMaxFiles);
    CHECK_THROWS_AS(
        ParseSettingsConfig({{"logging", {{"max_files", minimal::common::kMaxLogMaxFiles + 1}}}}),
        std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: a wrong-typed value names its key", "[settings_config]") {
    const auto message = [](const nlohmann::json& doc) {
        try {
            ParseSettingsConfig(doc);
        } catch (const std::runtime_error& error) {
            return std::string(error.what());
        }
        return std::string();
    };
    CHECK(message({{"default_model", 5}}).find("settings.json: default_model: must be a string") !=
          std::string::npos);
    CHECK(message({{"compaction", {{"auto_compact", "yes"}}}}).find("compaction.auto_compact") !=
          std::string::npos);
    CHECK(message({{"tools", {{"max_input_bytes", 1.5}}}}).find("tools.max_input_bytes") !=
          std::string::npos);
    // An integer that does not fit its field is an error, not a silent wrap.
    CHECK(message({{"tools", {{"max_parallel_tool_calls", 4294967296LL}}}}).find("must be at most 64") !=
          std::string::npos);
}

TEST_CASE("ParseSettingsConfig: server settings overridable and validated", "[settings_config]") {
    SECTION("defaults") {
        auto config = ParseSettingsConfig(nlohmann::json::object());
        CHECK(config.server.idle_grace_ms == 1000);
        CHECK(config.server.discovery_warmup);
    }
    SECTION("overridable individually") {
        auto config = ParseSettingsConfig(
            {{"server", {{"idle_grace_ms", 0}, {"discovery_warmup", false}}}});
        CHECK(config.server.idle_grace_ms == 0);
        CHECK_FALSE(config.server.discovery_warmup);
    }
    SECTION("bad values rejected") {
        CHECK_THROWS_AS(ParseSettingsConfig({{"server", {{"idle_grace_ms", -1}}}}),
                        std::runtime_error);
        // The linger in seconds is gone: refused, naming the way out.
        CHECK_THROWS_WITH(ParseSettingsConfig({{"server", {{"idle_shutdown_seconds", 5}}}}),
                          Catch::Matchers::ContainsSubstring("server.idle_shutdown_seconds") &&
                              Catch::Matchers::ContainsSubstring("idle_grace_ms") &&
                              Catch::Matchers::ContainsSubstring("--migrate-config"));
        // A grace the clock arithmetic cannot hold is refused, not wrapped.
        CHECK_THROWS_AS(
            ParseSettingsConfig({{"server", {{"idle_grace_ms", 9223372036854775807LL}}}}),
            std::runtime_error);
        CHECK_THROWS_AS(ParseSettingsConfig({{"server", {{"discovery_warmup", 15}}}}),
                        std::runtime_error);
        // The warm-up budget is gone: the fetch is a pending task now.
        CHECK_THROWS_WITH(
            ParseSettingsConfig({{"server", {{"discovery_warmup_timeout_seconds", 15}}}}),
            Catch::Matchers::ContainsSubstring("server.discovery_warmup_timeout_seconds") &&
                Catch::Matchers::ContainsSubstring("\"discovery_warmup\": false") &&
                Catch::Matchers::ContainsSubstring("--migrate-config"));
    }
}

TEST_CASE("LoadSettingsConfig: reads and parses a real file", "[settings_config]") {
    minimal::testing::TempDir tempdir;
    const auto path = tempdir.path() / "settings.json";
    { std::ofstream(path) << nlohmann::json{{"default_model", "openai-main"}}.dump(); }

    auto config = LoadSettingsConfig(path);
    CHECK(config.default_model == "openai-main");
}

TEST_CASE("LoadSettingsConfig: missing file throws", "[settings_config]") {
    CHECK_THROWS_AS(LoadSettingsConfig("/nonexistent/settings.json"), std::runtime_error);
}

TEST_CASE("ParseSettingsConfig: compaction_replace_percent defaults to 80, accepts 1..100",
          "[settings_config]") {
    CHECK(ParseSettingsConfig(nlohmann::json::object()).compaction.compaction_replace_percent == 80);
    CHECK(ParseSettingsConfig({{"compaction", {{"compaction_replace_percent", 60}}}})
              .compaction.compaction_replace_percent == 60);
    CHECK_THROWS(ParseSettingsConfig({{"compaction", {{"compaction_replace_percent", 0}}}}));
    CHECK(ParseSettingsConfig({{"compaction", {{"compaction_replace_percent", 100}}}})
              .compaction.compaction_replace_percent == 100);
    CHECK_THROWS(ParseSettingsConfig({{"compaction", {{"compaction_replace_percent", 101}}}}));
    CHECK_THROWS(ParseSettingsConfig({{"compaction", {{"compaction_replace_percent", "80"}}}}));
}

TEST_CASE("ParseSettingsConfig: context_contributors", "[settings_config][context]") {
    const auto defaults = ParseSettingsConfig(nlohmann::json::object());
    CHECK(defaults.context_contributors.max_bytes_per_section == 16384);

    const auto parsed =
        ParseSettingsConfig({{"context_contributors", {{"max_bytes_per_section", 0}}}});
    CHECK(parsed.context_contributors.max_bytes_per_section == 0);

    CHECK_THROWS(ParseSettingsConfig({{"context_contributors", 1}}));
    // Removed: a plugin's sections go with the plugin, and core's stay.
    for (const auto& value : {nlohmann::json::array({"memory"}), nlohmann::json::array()}) {
        CHECK_THROWS_WITH(
            ParseSettingsConfig({{"context_contributors", {{"disabled", value}}}}),
            Catch::Matchers::ContainsSubstring("context_contributors.disabled") &&
                Catch::Matchers::ContainsSubstring("was removed") &&
                Catch::Matchers::ContainsSubstring("--migrate-config"));
    }
    CHECK_THROWS(
        ParseSettingsConfig({{"context_contributors", {{"max_bytes_per_section", -1}}}}));
}

TEST_CASE("ParseSettingsConfig: provider_retry defaults ride out a short outage",
          "[settings_config]") {
    const auto config = ParseSettingsConfig(nlohmann::json::object());
    CHECK(config.provider_retry.max_retries == 8);
    CHECK(config.provider_retry.base_delay_ms == 1000);
    CHECK(config.provider_retry.max_delay_ms == 60000);
}

TEST_CASE("ParseSettingsConfig: provider_retry overridable, ceiling not below base",
          "[settings_config]") {
    const auto config = ParseSettingsConfig(
        {{"provider_retry", {{"max_retries", 0}, {"base_delay_ms", 0}, {"max_delay_ms", 0}}}});
    CHECK(config.provider_retry.max_retries == 0);
    CHECK(config.provider_retry.base_delay_ms == 0);
    CHECK(config.provider_retry.max_delay_ms == 0);

    CHECK_THROWS_WITH(
        ParseSettingsConfig({{"provider_retry", {{"base_delay_ms", 5000}, {"max_delay_ms", 100}}}}),
        Catch::Matchers::ContainsSubstring("max_delay_ms"));
    CHECK_THROWS(ParseSettingsConfig({{"provider_retry", {{"max_retries", -1}}}}));
    CHECK_THROWS(ParseSettingsConfig({{"provider_retry", {{"max_retries", 101}}}}));
    CHECK_THROWS(ParseSettingsConfig({{"provider_retry", {{"retries", 3}}}}));
}

TEST_CASE("ParseSettingsConfig: retention classes ship, merge, and refuse redefining keep",
          "[settings_config][retention]") {
    const auto defaults = ParseSettingsConfig(nlohmann::json::object()).sessions.retention;
    CHECK(defaults.Seconds("default") == std::optional<std::int64_t>(30 * 24 * 3600));
    CHECK(defaults.Seconds("runs") == std::optional<std::int64_t>(7 * 24 * 3600));
    CHECK(defaults.Seconds("scratch") == std::optional<std::int64_t>(0));
    CHECK(defaults.Defines("keep"));
    CHECK_FALSE(defaults.Seconds("keep"));
    CHECK(defaults.interactive_default == "keep");
    CHECK(defaults.headless_default == "default");
    CHECK(defaults.launched_default == "runs");

    const auto config = ParseSettingsConfig(nlohmann::json::parse(R"({
        "sessions": {
            "retention_classes": {"runs": "2d", "ci": "90m"},
            "retention_defaults": {"launched": "ci", "headless": "keep"}
        }})"));
    const auto& retention = config.sessions.retention;
    CHECK(retention.Seconds("runs") == std::optional<std::int64_t>(2 * 24 * 3600));
    CHECK(retention.Seconds("ci") == std::optional<std::int64_t>(90 * 60));
    CHECK(retention.Seconds("default"));  // the shipped ones stay
    CHECK(retention.launched_default == "ci");
    CHECK(retention.headless_default == "keep");
    CHECK(retention.interactive_default == "keep");

    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"keep": "1d"}}})")),
                      Catch::Matchers::ContainsSubstring("cannot be redefined"));
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"x": "soon"}}})")),
                      Catch::Matchers::ContainsSubstring("whole number"));
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"Bad Name": "1d"}}})")),
                      Catch::Matchers::ContainsSubstring("class name"));
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_defaults": {"launched": "nightly"}}})")),
                      Catch::Matchers::ContainsSubstring("names no retention class"));
}

TEST_CASE("retention durations parse and format round-trip", "[settings_config][retention]") {
    CHECK(ParseRetentionDuration("0") == std::optional<std::int64_t>(0));
    CHECK(ParseRetentionDuration("90m") == std::optional<std::int64_t>(5400));
    CHECK(ParseRetentionDuration("12h") == std::optional<std::int64_t>(43200));
    CHECK(ParseRetentionDuration("2w") == std::optional<std::int64_t>(14 * 86400));
    CHECK_FALSE(ParseRetentionDuration(""));
    CHECK_FALSE(ParseRetentionDuration("7"));
    CHECK_FALSE(ParseRetentionDuration("d"));
    CHECK_FALSE(ParseRetentionDuration("-1d"));
    CHECK_FALSE(ParseRetentionDuration("1.5d"));
    CHECK(FormatRetentionDuration(14 * 86400) == "14d");
    CHECK(FormatRetentionDuration(86400 * 30) == "30d");
    CHECK(FormatRetentionDuration(5400) == "90m");
    CHECK(FormatRetentionDuration(0) == "0");
}

TEST_CASE("retention durations: signs, overflow and rounding", "[settings_config][retention]") {
    CHECK_FALSE(ParseRetentionDuration("-0d"));
    CHECK_FALSE(ParseRetentionDuration("+1d"));
    CHECK_FALSE(ParseRetentionDuration(" 1d"));
    CHECK_FALSE(ParseRetentionDuration("1d "));
    CHECK_FALSE(ParseRetentionDuration("99999999999999999w"));  // past int64 seconds
    // Within int64 seconds, but its expiry in milliseconds wrapped and read as
    // long past: the whole class purged on the next sweep. A century at most.
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"long": "200000000000d"}}})")),
                      Catch::Matchers::ContainsSubstring("at most 36500d"));
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"long": "36501d"}}})")),
                      Catch::Matchers::ContainsSubstring("at most 36500d"));
    CHECK(ParseSettingsConfig(nlohmann::json::parse(
              R"({"sessions": {"retention_classes": {"long": "36500d"}}})"))
              .sessions.retention.Seconds("long") == std::optional<std::int64_t>(36500LL * 86400));
    CHECK(ParseRetentionDuration("007d") == std::optional<std::int64_t>(7 * 86400));
    CHECK(FormatRetentionDuration(30) == "1m");   // sub-minute rounds up, never "0"
    CHECK(FormatRetentionDuration(3600 * 25) == "25h");
    // A class named like a duration would be unusable from a preset.
    CHECK_THROWS_WITH(ParseSettingsConfig(nlohmann::json::parse(
                          R"({"sessions": {"retention_classes": {"7d": "7d"}}})")),
                      Catch::Matchers::ContainsSubstring("not a duration"));
}

TEST_CASE("ParseSettingsConfig: the subagent settings moved to the plugin's file",
          "[settings_config]") {
    // The subagents plugin owns its limits and default model now
    // (plugins.d/subagents.json); a settings.json still naming them gets the
    // new home and the migration, not a silent drop.
    using Catch::Matchers::ContainsSubstring;
    CHECK_THROWS_WITH(ParseSettingsConfig({{"max_concurrent_subagents", 4}}),
                      ContainsSubstring("plugins.d/subagents.json") &&
                          ContainsSubstring("max_concurrent") &&
                          ContainsSubstring("--migrate-config"));
    CHECK_THROWS_WITH(ParseSettingsConfig({{"default_subagent_model", "main/small"}}),
                      ContainsSubstring("plugins.d/subagents.json") &&
                          ContainsSubstring("default_model"));
}

TEST_CASE("the settings schema records the compaction trigger even when it is unset",
          "[settings_config][regression]") {
    // Parsed only when present: the /config form, built from this schema,
    // could neither see nor set the trigger validation enforces.
    const auto schema = minimal::config::DescribeSettingsConfig();
    for (const char* field : {"percent", "tokens", "buffer_tokens"}) {
        CAPTURE(field);
        CHECK(schema.dump().find(std::string("context_compaction_trigger.") + field) !=
              std::string::npos);
    }
}

TEST_CASE("the settings schema lists retention_defaults as its fields, not also as a value",
          "[settings_config][regression]") {
    // Describe() on the section recorded it as a "json" field too, so the
    // /config form showed a phantom row beside its three fields.
    const auto schema = minimal::config::DescribeSettingsConfig();
    bool section = false;
    int leaves = 0;
    for (const auto& field : schema.at("fields")) {
        const std::string path = field.value("path", "");
        if (path == "sessions.retention_defaults") section = true;
        if (path.rfind("sessions.retention_defaults.", 0) == 0) {
            ++leaves;
            CHECK_FALSE(field.value("doc", "").empty());
        }
    }
    CHECK_FALSE(section);
    CHECK(leaves == 3);
}

TEST_CASE("ParseSettingsConfig: fallback_models is a bounded list of model refs",
          "[settings_config][fallback]") {
    CHECK(ParseSettingsConfig(nlohmann::json::object()).fallback_models.empty());
    const auto config = ParseSettingsConfig(
        {{"fallback_models", {"openrouter/anthropic/claude-sonnet-4-5", "local/qwen3.5-4b"}}});
    CHECK(config.fallback_models ==
          std::vector<std::string>{"openrouter/anthropic/claude-sonnet-4-5", "local/qwen3.5-4b"});

    const auto message = [](const nlohmann::json& doc) {
        try {
            ParseSettingsConfig(doc);
        } catch (const std::runtime_error& error) {
            return std::string(error.what());
        }
        return std::string();
    };
    CHECK(message({{"fallback_models", {"qwen4"}}}).find("must be <provider>/<model>") !=
          std::string::npos);
    CHECK(message({{"fallback_models", {"local/"}}}).find("must be <provider>/<model>") !=
          std::string::npos);
    CHECK(message({{"fallback_models", "local/qwen4"}}).find("fallback_models") !=
          std::string::npos);
    CHECK(message({{"fallback_models", {"local/qwen4", 5}}}).find("fallback_models") !=
          std::string::npos);
    nlohmann::json bound = nlohmann::json::array();
    for (std::size_t i = 0; i < kMaxFallbackModels; ++i) {
        std::string ref = "local/m";
        ref += std::to_string(i);
        bound.push_back(ref);
    }
    CHECK(ParseSettingsConfig({{"fallback_models", bound}}).fallback_models.size() ==
          kMaxFallbackModels);
    bound.push_back("local/one-more");
    CHECK(message({{"fallback_models", bound}}).find("at most") != std::string::npos);
}

TEST_CASE("the settings schema offers fallback_models as a live list",
          "[settings_config][fallback]") {
    // Live: /config's edit reaches the registry (SetFallbackModels), and a
    // running session reads it when a turn falls back.
    const auto schema = minimal::config::DescribeSettingsConfig();
    bool found = false;
    for (const auto& field : schema.at("fields")) {
        if (field.value("path", "") != "fallback_models") continue;
        found = true;
        CHECK(field.value("type", "") == "string_list");
        CHECK(field.value("apply", "") == "live");
    }
    CHECK(found);
}
