#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <fstream>
#include <functional>
#include <limits>
#include <stdexcept>

#include "minimal/common/config_reader.hpp"
#include "minimal/common/json_config_loader.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal::config;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::Equals;

namespace {

std::string ErrorOf(const std::function<void()>& run) {
    try {
        run();
    } catch (const ConfigError& error) {
        return error.what();
    }
    return "";
}

}  // namespace

TEST_CASE("Reader: absent keys fall back, present keys are typed", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"flag": true, "n": 7, "s": "x", "d": 0.5})");
    Reader reader(doc, "f.json");
    CHECK(reader.Bool("flag", false));
    CHECK(reader.Int("n", 0) == 7);
    CHECK(reader.String("s", "") == "x");
    CHECK(reader.Double("d", 0.0) == 0.5);
    CHECK(reader.Int("missing", 42) == 42);
    reader.Finish();
}

TEST_CASE("Reader: a wrong type names file and full path", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"compaction": {"auto_compact": "yes"}})");
    Reader root(doc, "settings.json");
    Reader compaction = root.Object("compaction");
    CHECK_THAT(ErrorOf([&] { compaction.Bool("auto_compact", true); }),
               Equals("settings.json: compaction.auto_compact: must be true or false, got \"yes\""));
}

TEST_CASE("Reader: a float is never truncated into an integer", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"max_tokens": 4096.7})");
    Reader reader(doc, "providers.json", "providers.l");
    CHECK_THAT(ErrorOf([&] { reader.Int("max_tokens", 1); }),
               ContainsSubstring("providers.l.max_tokens: must be an integer"));
}

TEST_CASE("Reader: ranges are enforced, including huge unsigned values", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"a": 0, "b": 18446744073709551615})");
    Reader reader(doc, "f.json");
    CHECK_THAT(ErrorOf([&] { reader.Int("a", 1, 1, 10); }), ContainsSubstring("at least 1"));
    CHECK_THAT(ErrorOf([&] { reader.Int("b", 1, 1, 10); }), ContainsSubstring("at most 10"));
    // A negative max used to wrap in the unsigned guard, letting 2^64-1
    // through as -1.
    CHECK_THAT(ErrorOf([&] { reader.Int("b", -5, -10, -1); }), ContainsSubstring("at most -1"));
}

TEST_CASE("Reader: a number's range message names only the bounds that exist",
          "[config_reader][regression]") {
    // An infinite default bound dumped as JSON null: "between null and 1.0".
    nlohmann::json doc = nlohmann::json::parse(R"({"low": -2.5, "high": 3.5, "mid": 7.0})");
    doc["inf"] = std::numeric_limits<double>::infinity();
    Reader reader(doc, "f.json");
    CHECK_THAT(ErrorOf([&] { reader.Double("low", 0.0, 0.0); }),
               Equals("f.json: low: must be at least 0.0, got -2.5"));
    CHECK_THAT(ErrorOf([&] { reader.Double("high", 0.0, -std::numeric_limits<double>::infinity(),
                                           1.0); }),
               Equals("f.json: high: must be at most 1.0, got 3.5"));
    CHECK_THAT(ErrorOf([&] { reader.Double("mid", 0.0, 0.0, 1.0); }),
               ContainsSubstring("must be between 0.0 and 1.0"));
    CHECK_THAT(ErrorOf([&] { reader.Double("inf", 0.0); }),
               ContainsSubstring("inf: must be a finite number"));
}

TEST_CASE("Reader: an enum lists its choices", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"mode": "Trusted"})");
    Reader reader(doc, "settings.json", "project_local");
    CHECK_THAT(ErrorOf([&] { reader.Enum("mode", "trusted", {"trusted", "all", "none"}); }),
               Equals("settings.json: project_local.mode: must be one of \"trusted\", \"all\", "
                      "\"none\", got \"Trusted\""));
    // The value is quoted like every other reader's: escaped and cut short,
    // never pasted raw (a newline, a pasted key).
    const nlohmann::json long_value{{"mode", "line\n" + std::string(500, 'x')}};
    Reader long_reader(long_value, "settings.json");
    const std::string error =
        ErrorOf([&] { long_reader.Enum("mode", "trusted", {"trusted", "all"}); });
    CHECK_THAT(error, ContainsSubstring("got \"line\\n"));
    CHECK(error.find('\n') == std::string::npos);
    CHECK(error.size() < 300);
}

TEST_CASE("Reader: Finish reports an unknown key with the known set", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"defualt_model": "x", "// note": "comment"})");
    Reader reader(doc, "settings.json");
    reader.String("default_model", "");
    reader.Bool("background_wake", false);
    CHECK_THAT(ErrorOf([&] { reader.Finish(); }),
               Equals("settings.json: defualt_model: unknown field (known: background_wake, "
                      "default_model)"));
}

TEST_CASE("Reader: Finish in warn mode reports through the sink", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"typo": 1})");
    std::vector<std::string> warnings;
    Reader reader(doc, "ui.json", "", [&](const std::string& text) { warnings.push_back(text); });
    reader.Finish(UnknownKeys::kWarn);
    REQUIRE(warnings.size() == 1);
    CHECK_THAT(warnings.front(), ContainsSubstring("ui.json: typo: unknown field"));
}

TEST_CASE("Reader: a non-object section is an error, not defaults", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"compaction": "oops"})");
    Reader root(doc, "settings.json");
    CHECK_THAT(ErrorOf([&] { root.Object("compaction"); }),
               Equals("settings.json: compaction: must be an object, got \"oops\""));
}

TEST_CASE("Reader: string lists and maps are validated element-wise", "[config_reader]") {
    const auto doc = nlohmann::json::parse(
        R"({"list": "read", "mixed": ["a", 1], "map": {"X": "a\nb"}})");
    Reader reader(doc, "f.json");
    CHECK_THAT(ErrorOf([&] { reader.StringList("list"); }),
               ContainsSubstring("must be a list of strings"));
    CHECK_THAT(ErrorOf([&] { reader.StringList("mixed"); }),
               ContainsSubstring("must contain only strings"));
    CHECK_THAT(ErrorOf([&] { reader.MaybeStringMap("map"); }), ContainsSubstring("CR or LF"));
}

TEST_CASE("Reader: a string map's CR/LF key never reaches the message", "[config_reader]") {
    // The key was put into the error's path first: a wrong-typed value under
    // a key with a newline split the one-line error.
    const auto doc = nlohmann::json::parse(R"({"headers": {"X\nInjected": 1}})");
    Reader reader(doc, "f.json");
    const std::string error = ErrorOf([&] { reader.MaybeStringMap("headers"); });
    CHECK_THAT(error, ContainsSubstring("CR or LF"));
    CHECK(error.find('\n') == std::string::npos);
}

TEST_CASE("Reader: a key with an escape or a C1 control is folded, not quoted raw",
          "[config_reader][regression]") {
    // Not only CR/LF: an ESC or a two-byte C1 CSI in an unknown field or a
    // string map's key would reach a terminal as a control sequence.
    const auto doc = nlohmann::json::parse(
        "{\"a\\u001b[2Jb\": 1, \"m\": {\"k\\u009bx\": 2}}");
    Reader unknown(doc, "f.json");
    const std::string field = ErrorOf([&] { unknown.Finish(); });
    CHECK(field.find('\x1b') == std::string::npos);
    CHECK_THAT(field, ContainsSubstring("a [2Jb: unknown field"));
    Reader maps(doc, "f.json");
    const std::string entry = ErrorOf([&] { maps.MaybeStringMap("m"); });
    CHECK(entry.find("\xc2\x9b") == std::string::npos);
    CHECK_THAT(entry, ContainsSubstring("m.k x: must be a string"));
}

TEST_CASE("Reader: a key with a CR/LF never splits the error line", "[config_reader][regression]") {
    // Finish, ObjectMap and Entries put the file's own keys into the path
    // unscreened.
    const auto doc = nlohmann::json::parse(R"({"evil\ninjected": 1, "m": {"a\rb": 2}})");
    Reader reader(doc, "f.json");
    const std::string unknown = ErrorOf([&] { reader.Finish(); });
    CHECK_THAT(unknown, ContainsSubstring("evil injected: unknown field"));
    CHECK(unknown.find('\n') == std::string::npos);
    Reader maps(doc, "f.json");
    const std::string entry =
        ErrorOf([&] { maps.ObjectMap("m", nlohmann::json::object(), {}, [](auto&, auto&) {}); });
    CHECK_THAT(entry, ContainsSubstring("m.a b: must be an object"));
    CHECK(entry.find('\r') == std::string::npos);
}

TEST_CASE("Reader: a value quoted into a failure never splits the error line",
          "[config_reader][regression]") {
    // Callers quote the file's own strings (a server name, a selector) into
    // the message.
    const auto doc = nlohmann::json::parse(R"({"name": "a\nforged"})");
    Reader reader(doc, "f.json");
    const std::string error = ErrorOf(
        [&] { reader.Fail("name", "bad name '" + doc["name"].get<std::string>() + "'"); });
    CHECK(error.find('\n') == std::string::npos);
    CHECK_THAT(error, ContainsSubstring("bad name 'a"));
}

TEST_CASE("Reader: a string map's type error names the type, never the value",
          "[config_reader][regression]") {
    // env/headers maps hold credentials; the error quoted them into the
    // startup diagnostic.
    const auto doc = nlohmann::json::parse(
        R"({"env": {"TOKEN": {"v": "sk-live-1"}}, "headers": "Bearer sk-live-2"})");
    Reader reader(doc, "f.json");
    const std::string inner = ErrorOf([&] { reader.MaybeStringMap("env"); });
    CHECK_THAT(inner, ContainsSubstring("must be a string, got object"));
    CHECK(inner.find("sk-live") == std::string::npos);
    const std::string whole = ErrorOf([&] { reader.MaybeStringMap("headers"); });
    CHECK_THAT(whole, ContainsSubstring("got string"));
    CHECK(whole.find("sk-live") == std::string::npos);
}

TEST_CASE("Reader: comment keys are skipped by Entries", "[config_reader]") {
    const auto doc = nlohmann::json::parse(R"({"models": {"//": "c", "a": {}}})");
    Reader reader(doc, "f.json");
    const auto entries = reader.Entries("models");
    REQUIRE(entries.size() == 1);
    CHECK(entries.front().first == "a");
    reader.Finish();
}

TEST_CASE("LoadJsonConfig: any exception from the parser is a labelled ConfigError",
          "[config_reader][regression]") {
    // A parser can reach plugin code (a provider hook) that throws a plain
    // std::exception; it used to escape unlabelled, past callers that catch
    // ConfigError to record a config problem.
    const minimal::testing::TempDir dir;
    const auto path = dir.path() / "f.json";
    std::ofstream(path) << "{}";
    const auto load = [&] {
        (void)LoadJsonConfig<int>(path, "f.json", AbsencePolicy::kThrow,
                                  EmptyFilePolicy::kTreatAsMalformed,
                                  [](const nlohmann::json&) -> int {
                                      throw std::runtime_error("hook refused");
                                  });
    };
    CHECK_THAT(ErrorOf(load), Equals("f.json: hook refused"));
}

TEST_CASE("LoadJsonConfig: an unlabelled or non-standard throw still names the file",
          "[config_reader][regression]") {
    // A parser passing a nested ConfigError through unlabelled, or a hook
    // throwing a non-std type, escaped without the "<label>: " prefix.
    const minimal::testing::TempDir dir;
    const auto path = dir.path() / "f.json";
    std::ofstream(path) << "{}";
    const auto load = [&](const std::function<int(const nlohmann::json&)>& parse) {
        return ErrorOf([&] {
            (void)LoadJsonConfig<int>(path, "f.json", AbsencePolicy::kThrow,
                                      EmptyFilePolicy::kTreatAsMalformed, parse);
        });
    };
    CHECK_THAT(load([](const nlohmann::json&) -> int { throw ConfigError("entry 'x': bad"); }),
               Equals("f.json: entry 'x': bad"));
    CHECK_THAT(load([](const nlohmann::json&) -> int { throw ConfigError("f.json: own label"); }),
               Equals("f.json: own label"));
    CHECK_THAT(load([](const nlohmann::json&) -> int { throw 7; }),
               ContainsSubstring("f.json: "));
}

TEST_CASE("LoadJsonConfig: a required file that is empty is refused, not defaulted",
          "[config_reader][regression]") {
    const minimal::testing::TempDir dir;
    const auto path = dir.path() / "f.json";
    std::ofstream(path).flush();
    const std::string error = ErrorOf([&] {
        (void)LoadJsonConfig<int>(path, "f.json", AbsencePolicy::kThrow,
                                  EmptyFilePolicy::kTreatAsAbsent,
                                  [](const nlohmann::json&) { return 1; });
    });
    CHECK_THAT(error, Equals("f.json: the file is empty"));
}

TEST_CASE("LoadJsonConfig: a document past the config file cap is refused unparsed",
          "[config_reader][regression]") {
    // Config documents share one bound (kMaxConfigFileBytes) with presets,
    // themes and the trust file; the loader used to read and parse up to the
    // general 64 MiB ReadFile default.
    const minimal::testing::TempDir dir;
    const auto path = dir.path() / "big.json";
    std::ofstream(path) << "\"" << std::string(minimal::common::kMaxConfigFileBytes, 'x') << "\"";
    bool parsed = false;
    const auto load = [&] {
        (void)LoadJsonConfig<int>(path, "big.json", AbsencePolicy::kThrow,
                                  EmptyFilePolicy::kTreatAsMalformed,
                                  [&parsed](const nlohmann::json&) {
                                      parsed = true;
                                      return 0;
                                  });
    };
    const std::string error = ErrorOf(load);
    CHECK_THAT(error, ContainsSubstring("big.json: file exceeds the " +
                                        std::to_string(minimal::common::kMaxConfigFileBytes)));
    CHECK_FALSE(parsed);
}

TEST_CASE("LoadJsonConfig: a document exactly at the config file cap is read",
          "[config_reader][regression]") {
    // The cap is inclusive: the largest document allowed is kMaxConfigFileBytes.
    const minimal::testing::TempDir dir;
    const auto path = dir.path() / "full.json";
    // A JSON string of exactly the cap: two quotes around cap - 2 bytes.
    std::ofstream(path) << "\"" << std::string(minimal::common::kMaxConfigFileBytes - 2, 'x')
                        << "\"";
    REQUIRE(std::filesystem::file_size(path) == minimal::common::kMaxConfigFileBytes);
    const int size = LoadJsonConfig<int>(path, "full.json", AbsencePolicy::kThrow,
                                         EmptyFilePolicy::kTreatAsMalformed,
                                         [](const nlohmann::json& doc) {
                                             return static_cast<int>(
                                                 doc.get_ref<const std::string&>().size());
                                         });
    CHECK(size == static_cast<int>(minimal::common::kMaxConfigFileBytes - 2));
}
