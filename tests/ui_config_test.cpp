#include "minimal/client/ui_config.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "log_capture.hpp"
#include "minimal/testing/temp_dir.hpp"

namespace minimal::client {

namespace {

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream contents;
    contents << in.rdbuf();
    return contents.str();
}

}  // namespace

TEST_CASE("SaveThemePreference seeds a fresh ui.json with only the theme key") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    CHECK(SaveThemePreference(dir, "lucent-crm"));
    const auto config = LoadUiConfig(dir);
    CHECK(config.theme == "lucent-crm");
}

TEST_CASE("SaveThemePreference preserves every other key in the file") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    {
        std::ofstream out(dir / "ui.json");
        out << R"({
  "status_segments": {"agent": false},
  "scrollback_window_max_messages": 77,
  "tool_output_buffer_bytes": 8192,
  "theme": "dark"
})";
    }
    SaveThemePreference(dir, "lucent-grn");

    const auto config = LoadUiConfig(dir);
    CHECK(config.theme == "lucent-grn");
    REQUIRE(config.status_segments.count("agent") == 1);
    CHECK(config.status_segments.at("agent").hidden);
    CHECK(config.scrollback_window_max_messages == 77);
    CHECK(config.tool_output_buffer_bytes == 8192);
    // The atomic-rename write must not leave a tmp sibling behind.
    CHECK_FALSE(std::filesystem::exists(dir / "ui.json.tmp"));
}

TEST_CASE("SaveThemePreference refuses to rewrite a malformed ui.json") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const std::string original = "{ this is not json";
    {
        std::ofstream out(dir / "ui.json");
        out << original;
    }
    // Not recorded, and it says so: /theme tells the user (the log is
    // file-only, and "theme switched" alone read as saved).
    CHECK_FALSE(SaveThemePreference(dir, "lucent-crm"));
    // Same discipline as client-plugins.json's writer: bytes we cannot parse
    // are the user's, and silently replacing them would destroy their config.
    CHECK(ReadAll(dir / "ui.json") == original);
}

TEST_CASE("SaveThemePreference refuses to rewrite a ui.json it cannot read") {
    // root bypasses POSIX read permission checks entirely -- chmod-000 would
    // still open fine, making this test spuriously pass regardless of
    // whether the production code distinguishes "unreadable" from "empty".
    if (::geteuid() == 0) {
        WARN("skipped: running as root, which bypasses POSIX read permissions");
        return;
    }
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto path = dir / "ui.json";
    const std::string original = R"({"theme": "dark", "status_segments": {"version": false}})";
    {
        std::ofstream out(path);
        out << original;
    }
    std::filesystem::permissions(path, std::filesystem::perms::none);
    SaveThemePreference(dir, "lucent-crm");
    std::filesystem::permissions(
        path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    // Same discipline as the malformed-JSON case: bytes we could not even
    // read are never replaced with a fresh, near-empty document.
    CHECK(ReadAll(path) == original);
}

TEST_CASE("SaveThemePreference warns instead of throwing when the config dir cannot exist") {
    // A regular file where the config dir belongs: create_directories threw
    // filesystem_error out of the /theme handler inside the running TUI.
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    { std::ofstream(dir / "file") << "x"; }
    CHECK_NOTHROW(SaveThemePreference(dir / "file" / "config", "lucent-crm"));
    CHECK_NOTHROW(SaveThemePreference(dir, "bad\xff-name"));
}

TEST_CASE("a ui.json that cannot be read is said so, not called malformed") {
    // A directory in the file's place: the istreambuf read ended on its
    // error like end of file, and the empty result was reported malformed.
    const minimal::testing::TempDir tmp;
    std::filesystem::create_directories(tmp.path() / "ui.json");
    minimal::testing::LogCapture log;
    // Logged once, and only logged: the startup hold puts the log's
    // warnings on the terminal before the TUI takes it (a direct print as
    // well showed each twice).
    const auto said = tmp.path() / "stderr.txt";
    std::fflush(stderr);
    const int saved = ::dup(STDERR_FILENO);
    const int into = ::open(said.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(saved >= 0);
    REQUIRE(into >= 0);
    ::dup2(into, STDERR_FILENO);
    ::close(into);
    const UiConfig config = LoadUiConfig(tmp.path());
    std::fflush(stderr);
    ::dup2(saved, STDERR_FILENO);
    ::close(saved);
    CHECK(config.theme == UiConfig{}.theme);
    CHECK(log.Count("ui.json cannot be read") == 1);
    CHECK(log.Count("malformed") == 0);
    CHECK(ReadAll(said).find("ui.json cannot be read") == std::string::npos);
}

TEST_CASE("a field warning in ui.json reaches the log") {
    // It went to stderr only: client.log never heard of a typo.
    const minimal::testing::TempDir tmp;
    { std::ofstream(tmp.path() / "ui.json") << R"({"them": "light"})"; }
    minimal::testing::LogCapture log;
    (void)LoadUiConfig(tmp.path());
    CHECK(log.Count("them") == 1);   // once: no second print of it
}

TEST_CASE("an empty ui.json takes a theme preference like a missing one") {
    const minimal::testing::TempDir tmp;
    { std::ofstream(tmp.path() / "ui.json"); }
    {
        minimal::testing::LogCapture log;   // read: defaults, not "malformed"
        CHECK(LoadUiConfig(tmp.path()).theme == UiConfig{}.theme);
        CHECK(log.Count("malformed") == 0);
    }
    { std::ofstream(tmp.path() / "ui.json") << "  \n"; }
    {
        minimal::testing::LogCapture log;   // blank: the same
        CHECK(LoadUiConfig(tmp.path()).theme == UiConfig{}.theme);
        CHECK(log.Count("malformed") == 0);
    }
    SaveThemePreference(tmp.path(), "light");
    CHECK(LoadUiConfig(tmp.path()).theme == "light");
}

TEST_CASE("status_segments that is not an object is ignored, and the rest of ui.json still reads") {
    // Regression: Entries() threw outside the lenient wrapper -- the TUI
    // exited with "internal error" and `minimal status-bar` terminated.
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    {
        std::ofstream out(dir / "ui.json");
        out << R"({"theme": "light", "status_segments": []})";
    }
    UiConfig config;
    REQUIRE_NOTHROW(config = LoadUiConfig(dir));
    CHECK(config.theme == "light");
    CHECK(config.status_segments.empty());
}

TEST_CASE("status_segments: false hides, an object moves field by field, a bad entry is skipped") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    {
        std::ofstream out(dir / "ui.json");
        out << R"({"status_segments": {
  "agent": false,
  "cost": {"side": "right", "order": 5},
  "tokens": {"order": 15},
  "model": {},
  "activity": true,
  "todo": "left",
  "paused": {"side": "middle"}
}})";
    }
    const auto config = LoadUiConfig(dir);
    const auto& segments = config.status_segments;
    REQUIRE(segments.count("agent") == 1);
    CHECK(segments.at("agent").hidden);
    REQUIRE(segments.count("cost") == 1);
    CHECK(segments.at("cost").side == plugins::StatusPlacement::Side::kRight);
    CHECK(segments.at("cost").order == 5);
    REQUIRE(segments.count("tokens") == 1);
    CHECK_FALSE(segments.at("tokens").side.has_value());   // kept: the segment's own
    CHECK(segments.at("tokens").order == 15);
    CHECK(segments.count("model") == 1);    // nothing set: does nothing, not an error
    CHECK(segments.count("activity") == 0); // true means nothing
    CHECK(segments.count("todo") == 0);     // neither false nor an object
    CHECK(segments.count("paused") == 0);   // not a side
}

TEST_CASE("status_format is retired: an unknown key, the rest of the file still read") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    {
        std::ofstream out(dir / "ui.json");
        out << R"({"status_format": "{version}", "theme": "light"})";
    }
    const auto config = LoadUiConfig(dir);
    CHECK(config.theme == "light");
    CHECK(config.status_segments.empty());
}

TEST_CASE("side_panel: width and shown, each field on its own, defaults when unset") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    const auto load = [&dir](const std::string& json) {
        std::ofstream(dir / "ui.json") << json;
        return LoadUiConfig(dir).side_panel;
    };

    // Unset: 32 columns, closed at startup.
    auto side = load(R"({"theme": "light"})");
    CHECK(side.width == kDefaultSidePanelColumns);
    CHECK_FALSE(side.shown);

    side = load(R"({"side_panel": {"width": 40, "shown": true}})");
    CHECK(side.width == 40);
    CHECK(side.shown);

    // Out of range or the wrong type: warned, that field keeps its default,
    // the other still applies; an unknown field is warned and ignored.
    side = load(R"({"side_panel": {"width": 4, "shown": true, "side": "right"}})");
    CHECK(side.width == kDefaultSidePanelColumns);
    CHECK(side.shown);
    side = load(R"({"side_panel": {"width": 1000}})");
    CHECK(side.width == kDefaultSidePanelColumns);
    // The bounds themselves are in range.
    side = load(R"({"side_panel": {"width": 16}})");
    CHECK(side.width == kMinSidePanelColumns);
    side = load(R"({"side_panel": {"width": 120}})");
    CHECK(side.width == kMaxSidePanelColumns);
    side = load(R"({"side_panel": {"width": 15}})");
    CHECK(side.width == kDefaultSidePanelColumns);
    side = load(R"({"side_panel": {"width": 121}})");
    CHECK(side.width == kDefaultSidePanelColumns);
    side = load(R"({"side_panel": {"width": 24, "shown": "yes"}})");
    CHECK(side.width == 24);
    CHECK_FALSE(side.shown);

    // Not an object: ignored, and the rest of the file still reads.
    std::ofstream(dir / "ui.json") << R"({"side_panel": 32, "theme": "light"})";
    UiConfig config;
    REQUIRE_NOTHROW(config = LoadUiConfig(dir));
    CHECK(config.theme == "light");
    CHECK(config.side_panel.width == kDefaultSidePanelColumns);
}

}  // namespace minimal::client
