#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>

#include "minimal/client/keybindings.hpp"
#include "minimal/client/view/status_bar.hpp"
#include "minimal/testing/temp_dir.hpp"

using namespace minimal;
using minimal::testing::TempDir;

// --- keybindings ------------------------------------------------------------

TEST_CASE("Keybindings::Parse reads action -> key pairs", "[keybindings]") {
    const auto kb = client::Keybindings::Parse(R"({"tab.close": "ctrl+w", "app.quit": "ctrl+q"})");

    CHECK(kb.KeyFor("tab.close") == "ctrl+w");
    CHECK(kb.KeyFor("app.quit") == "ctrl+q");
}

TEST_CASE("unknown action names are kept, not rejected", "[keybindings]") {
    // Client plugins (E5) register views addressable from this file by
    // runtime-chosen ids. A file written for a newer build must load here, and
    // a file this build writes must survive an older build. Proven
    // load-bearing: throwing on unknown names fails this case.
    const auto kb = client::Keybindings::Parse(R"({"some_future_plugin.view": "ctrl+7"})");

    REQUIRE(kb.all().count("some_future_plugin.view") == 1);
    CHECK(kb.KeyFor("some_future_plugin.view") == "ctrl+7");
}

TEST_CASE("a non-string value is a malformed file, named", "[keybindings]") {
    CHECK_THROWS_WITH(client::Keybindings::Parse(R"({"tab.close": 7})"),
                      Catch::Matchers::ContainsSubstring("tab.close"));
}

TEST_CASE("malformed JSON is rejected with a reason", "[keybindings]") {
    CHECK_THROWS(client::Keybindings::Parse("{oops"));
    CHECK_THROWS(client::Keybindings::Parse("[]"));
}

TEST_CASE("Load names a keybindings.json it cannot read, not a malformed one", "[keybindings]") {
    // A directory in the file's place read as an empty file through the
    // ifstream, and was reported as malformed JSON.
    TempDir dir;
    std::filesystem::create_directories(dir.path() / "keybindings.json");
    try {
        (void)client::Keybindings::Load(dir.path());
        FAIL("Load accepted a directory");
    } catch (const std::exception& error) {
        CHECK_THAT(error.what(), Catch::Matchers::ContainsSubstring("cannot be read"));
    }
}

TEST_CASE("a // key is a comment, whatever it holds", "[keybindings]") {
    // Kept as an action (warned about at startup), and a non-string one threw
    // the user's whole file away.
    const auto kb = client::Keybindings::Parse(
        R"({"//": ["bindings for", "my laptop"], "// note": "alt+j", "tab.next": "alt+j"})");
    CHECK(kb.KeyFor("tab.next") == "alt+j");
    CHECK(kb.KeyFor("//").empty());
    CHECK(kb.KeyFor("// note").empty());
    CHECK(kb.warnings().empty());   // no collision with the comment's text
}

TEST_CASE("Load on a fresh config dir yields the defaults", "[keybindings]") {
    TempDir dir;

    const auto kb = client::Keybindings::Load(dir.path());

    // The core actions all carry defaults; a first run is usable, not a blank
    // slate the user has to author before anything works.
    CHECK(kb.KeyFor("tab.next") == "alt+down");
    CHECK(kb.KeyFor("app.quit") == "ctrl+q");
    CHECK(kb.KeyFor("chat.load_older") == "pageup");   // chat.scroll_bottom is the chat-view's
    CHECK(kb.KeyFor("nonexistent.action", "x") == "x");
}

TEST_CASE("ApplyDefaults fills an empty table with every core action", "[keybindings]") {
    // The malformed-file fallback (tui_bootstrap's catch arm): Parse("{}") is
    // an EMPTY table, and a broken keybindings.json must degrade to the
    // defaults -- not to "every core action, quit included, unbound".
    auto kb = client::Keybindings::Parse("{}");
    REQUIRE(kb.all().empty());

    kb.ApplyDefaults();

    CHECK(kb.KeyFor("app.quit") == "ctrl+q");
    CHECK(kb.KeyFor("tab.next") == "alt+down");
    CHECK(kb.KeyFor("turn.cancel") == "escape");
}

TEST_CASE("ApplyDefaults never overwrites a binding already present", "[keybindings]") {
    auto kb = client::Keybindings::Parse(R"({"app.quit": "ctrl+9"})");

    kb.ApplyDefaults();

    // The user's own binding wins over the default for the same action -- the
    // same rule Load's default-fill has always applied.
    CHECK(kb.KeyFor("app.quit") == "ctrl+9");
    CHECK(kb.KeyFor("tab.next") == "alt+down");
}

TEST_CASE("Load reads the user's file and fills only what it omits", "[keybindings]") {
    TempDir dir;
    { std::ofstream out(dir.path() / "keybindings.json"); out << R"({"tab.next": "ctrl+l"})"; }

    const auto kb = client::Keybindings::Load(dir.path());

    // The user's binding wins for the action they named...
    CHECK(kb.KeyFor("tab.next") == "ctrl+l");
    // ...and the defaults still stand for everything they did not. An upgrade
    // that adds a core action must work without rewriting anyone's file.
    CHECK(kb.KeyFor("app.quit") == "ctrl+q");
}

// Regression: bundled/keybindings.json (the file `cmake --install` copies
// into a fresh config dir) fell behind DefaultBindings() by six actions --
// Load's own default-filling (above) means the app still WORKED with the
// missing ones, but a user reading their own keybindings.json to see what's
// bound would never learn those six existed at all. This is the assertion
// Load's tolerance can't provide: the SHIPPED FILE, not just the code
// defaults, must name every core action.
TEST_CASE("bundled/keybindings.json has an entry for every core action",
          "[keybindings]") {
    std::ifstream in(std::filesystem::path(MINIMAL_BUNDLED_DIR) / "keybindings.json");
    REQUIRE(in.is_open());
    const std::string contents((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    const auto bundled = client::Keybindings::Parse(contents);

    // A path that can never exist resolves Load to pure code defaults
    // (its own "fresh config dir" branch) -- the code-side source of truth.
    const auto defaults = client::Keybindings::Load("/nonexistent/minimal-keybindings-sync-check");

    for (const auto& [action, key] : defaults.all()) {
        INFO("action: " << action);
        REQUIRE(bundled.all().count(action) == 1);
        CHECK(bundled.KeyFor(action) == key);
    }
    // And the other way: nothing in the shipped file that core does not
    // define (a stale or misspelled entry would sit there, binding nothing).
    for (const auto& [action, key] : bundled.all()) {
        INFO("bundled action: " << action);
        CHECK(client::Keybindings::IsCoreAction(action));
    }
    CHECK(bundled.warnings().empty());
}

TEST_CASE("collisions compare the encoded key, not the spelling", "[keybindings]") {
    // ctrl+alt+j sends ESC LF -- one of alt+enter's encodings -- though no
    // spelling rule makes them the same name.
    auto keys = client::Keybindings::Parse(
        R"({"chat.scroll_down": "ctrl+alt+j", "prompt.newline": "alt+enter"})");
    REQUIRE(keys.warnings().size() == 1);
    CHECK(keys.warnings()[0].find("same key") != std::string::npos);

    // A plugin default beside such a key names the clash.
    auto fresh = client::Keybindings::Parse(R"({"prompt.newline": "alt+enter"})");
    std::string clash;
    CHECK(fresh.EnsureDefault("chat.scroll_down", "ctrl+alt+m", &clash));   // ESC CR
    CHECK(clash == "prompt.newline");
}

TEST_CASE("no collision is claimed for a removed action or an unapplied default",
          "[keybindings]") {
    // A removed action fires nothing: it was said to fight a live one.
    auto removed = client::Keybindings::Parse(R"({"group.next": "alt+n", "tab.next": "alt+n"})");
    REQUIRE(removed.warnings().size() == 1);
    CHECK(removed.warnings()[0].find("no longer an action") != std::string::npos);

    // tab.next rebound: its default alt+down is never applied, so it cannot
    // collide with tab.previous moved onto alt+down. Said once, not per call.
    auto moved = client::Keybindings::Parse(R"({"tab.next": "alt+pageup", "tab.previous": "alt+down"})");
    moved.ApplyDefaults();
    CHECK(moved.warnings().empty());
    moved.ApplyDefaults();
    CHECK(moved.warnings().empty());
}

TEST_CASE("EnsureDefault clears its out-param and names the reserved ctrl+c", "[keybindings]") {
    auto keys = client::Keybindings::Parse("{}");
    std::string clash = "stale";
    CHECK(keys.EnsureDefault("plugin.view", "alt+j", &clash));
    CHECK(clash.empty());   // no collision: no stale name left behind
    CHECK(keys.EnsureDefault("other.view", "ctrl+c", &clash));
    CHECK(clash.find("cancel/quit") != std::string::npos);
}

TEST_CASE("a malformed file's error names its path", "[keybindings]") {
    TempDir dir;
    { std::ofstream out(dir.path() / "keybindings.json"); out << "{oops"; }
    CHECK_THROWS_WITH(client::Keybindings::Load(dir.path()),
                      Catch::Matchers::ContainsSubstring((dir.path() / "keybindings.json").string()));
}

TEST_CASE("binding warnings are handed to the caller, not only logged", "[keybindings]") {
    // They went to client.log while every sibling startup warning went to
    // stderr: a user who bound two actions to one key never saw why one of
    // them did nothing.
    auto keys = client::Keybindings::Parse(R"({"tab.next": "alt+n", "tab.previous": "alt+n"})");
    REQUIRE(keys.warnings().size() == 1);
    CHECK(keys.warnings()[0].find("alt+n") != std::string::npos);

    auto reserved = client::Keybindings::Parse(R"({"tab.next": "ctrl+c"})");
    reserved.ApplyDefaults();
    REQUIRE_FALSE(reserved.warnings().empty());
    CHECK(reserved.warnings().back().find("can never fire") != std::string::npos);

    CHECK(client::Keybindings::Parse(R"({"tab.next": "alt+n"})").warnings().empty());
}

TEST_CASE("a plugin default on a key something else holds names the clash", "[keybindings]") {
    // Regression: slot defaults (chat.*, prompt.*) were folded in without the
    // collision warning core defaults get, so a user binding on the same key
    // silently killed one of the two.
    auto keys = client::Keybindings::Parse(R"({"member.pop_out": "alt+t"})");
    std::string clash;
    CHECK(keys.EnsureDefault("chat.toggle_timestamps", "alt+t", &clash));
    CHECK(clash == "member.pop_out");
    clash.clear();
    CHECK(keys.EnsureDefault("chat.other", "alt+q", &clash));
    CHECK(clash.empty());
    // Already bound: not a default, not a clash.
    CHECK_FALSE(keys.EnsureDefault("chat.other", "alt+w", &clash));
}

TEST_CASE("a binding to a removed action is kept, and said at startup", "[keybindings]") {
    // group.* and the tab filters went with the flat tab list: the binding
    // does nothing now, and --migrate-config is what rewrites the file.
    const auto keys = client::Keybindings::Parse(
        R"({"group.next": "alt+.", "tab.filter_group": "alt+v", "my.view": "alt+t"})");
    CHECK(keys.KeyFor("group.next") == "alt+.");   // kept, inert
    const auto& warnings = keys.warnings();
    REQUIRE(warnings.size() == 2);
    const auto said = [&](const std::string& needle) {
        for (const auto& line : warnings) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    };
    CHECK(said("'group.next' is no longer an action ('member.next' replaced it)"));
    CHECK(said("'tab.filter_group' is no longer an action"));
    CHECK(said("--migrate-config"));
}
