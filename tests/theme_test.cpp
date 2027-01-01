#include "minimal/client/sdk/theme.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>
#include <nlohmann/json.hpp>

#include "minimal/testing/temp_dir.hpp"

namespace minimal::client {

TEST_CASE("Theme parses roles and applies the color depth at load") {
    const auto theme = Theme::Parse(R"({
        "name": "test",
        "colors": {"user_message": "#ff0000", "error": "#0f0"}
    })",
                                    ColorDepth::Palette256);
    CHECK(theme.name() == "test");
    CHECK(theme.size() == 2);
    // Downsampled at load, not at query: truecolor #ff0000 became palette 196.
    CHECK(theme.ColorFor("user_message") == ftxui::Color(ftxui::Color::Palette256(196)));
    CHECK(theme.ColorFor("error") == ftxui::Color(ftxui::Color::Palette256(46)));
    // A role the theme does not set falls back to the terminal default.
    CHECK(theme.ColorFor("attention") == ftxui::Color::Default);
}

TEST_CASE("Theme keeps roles nothing in this build reads") {
    // Forward compatibility: a theme shared with a newer build must stay
    // loadable rather than erroring on the unknown role.
    const auto theme = Theme::Parse(R"({
        "name": "t", "colors": {"future_role": "#123456"}
    })",
                                    ColorDepth::Truecolor);
    CHECK(theme.ColorFor("future_role") == ftxui::Color(0x12, 0x34, 0x56));
}

TEST_CASE("Theme rejects malformed colors, naming the role") {
    CHECK_THROWS_WITH(Theme::Parse(R"({"colors": {"error": "red"}})", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("error"));
    CHECK_THROWS_WITH(Theme::Parse(R"({"colors": {"error": "#gg0000"}})", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("error"));
    CHECK_THROWS_WITH(Theme::Parse(R"({"colors": {"error": 12}})", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("error"));
    CHECK_THROWS_WITH(Theme::Parse("not json", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("malformed JSON"));
    CHECK_THROWS_WITH(Theme::Parse(R"({"name": "x"})", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("colors"));
    // The wrong SHAPE is a runtime_error too (what Theme::Load catches),
    // never a json::type_error escaping it.
    CHECK_THROWS_AS(Theme::Parse(R"([1, 2])", ColorDepth::Truecolor), std::runtime_error);
    CHECK_THROWS_AS(Theme::Parse(R"({"name": 7, "colors": {}})", ColorDepth::Truecolor),
                    std::runtime_error);
    CHECK_THROWS_WITH(Theme::Parse(R"({"name": 7, "colors": {}})", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("name"));
}

TEST_CASE("A malformed plugin-section color is skipped, not fatal to the theme") {
    const auto theme = Theme::Parse(
        R"({"colors": {"error": "#ff0000"},
            "sections": {"p": {"bad": "#zz0000", "good": "#010203"}}})",
        ColorDepth::Truecolor);
    CHECK(theme.ColorFor("error") == ftxui::Color(0xff, 0x00, 0x00));
    CHECK(theme.ColorFor("p.good") == ftxui::Color(0x01, 0x02, 0x03));
    CHECK(theme.ColorFor("p.bad") == ftxui::Color::Default);
}

TEST_CASE("Theme::Load reads <dir>/<name>.json and reports the path on failure") {
    const minimal::testing::TempDir tmp;
    const auto& dir = tmp.path();
    {
        std::ofstream out(dir / "unit.json");
        out << R"({"name": "unit", "colors": {"error": "#ff0000"}})";
    }
    const auto theme = Theme::Load(dir, "unit", ColorDepth::Truecolor);
    CHECK(theme.ColorFor("error") == ftxui::Color(255, 0, 0));
    // Named by its file, whatever the document calls itself.
    {
        std::ofstream out(dir / "mine.json");
        out << R"({"name": "My Theme", "colors": {}})";
    }
    CHECK(Theme::Load(dir, "mine", ColorDepth::Truecolor).name() == "mine");

    CHECK_THROWS_WITH(Theme::Load(dir, "missing", ColorDepth::Truecolor),
                      Catch::Matchers::ContainsSubstring("missing.json"));
}

TEST_CASE("ColorDepth::None loads every role as the terminal default") {
    const auto theme = Theme::Parse(R"({"colors": {"error": "#ff0000"}})", ColorDepth::None);
    CHECK(theme.depth() == ColorDepth::None);
    CHECK(theme.ColorFor("error") == ftxui::Color::Default);
}

namespace {

ftxui::Cell RenderOneCell(const ftxui::Decorator& style) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(1), ftxui::Dimension::Fixed(1));
    ftxui::Render(screen, ftxui::text("x") | style);
    return screen.CellAt(0, 0);
}

}  // namespace

TEST_CASE("SelectionStyle uses the theme's roles and falls back to inverted") {
    const auto themed = Theme::Parse(
        R"({"colors": {"row_focused": "#ff0000", "status_bar_bg": "#000080"}})",
        ColorDepth::Truecolor);
    const ftxui::Cell cell = RenderOneCell(SelectionStyle(themed));
    CHECK_FALSE(cell.inverted);
    CHECK(cell.foreground_color == ftxui::Color(255, 0, 0));
    CHECK(cell.background_color == ftxui::Color(0, 0, 0x80));

    // Either role missing (a partial theme, or ColorDepth::None): the cursor
    // must stay visible, so the terminal's own swap is the fallback.
    const auto partial =
        Theme::Parse(R"({"colors": {"row_focused": "#ff0000"}})", ColorDepth::Truecolor);
    CHECK(RenderOneCell(SelectionStyle(partial)).inverted);
    const auto none = Theme::Parse(
        R"({"colors": {"row_focused": "#ff0000", "status_bar_bg": "#000080"}})",
        ColorDepth::None);
    CHECK(RenderOneCell(SelectionStyle(none)).inverted);

    // `cursor` wins over row_focused when a theme sets it.
    const auto with_cursor = Theme::Parse(
        R"({"colors": {"row_focused": "#ff0000", "cursor": "#00ff00", "status_bar_bg": "#000080"}})",
        ColorDepth::Truecolor);
    CHECK(RenderOneCell(SelectionStyle(with_cursor)).foreground_color == ftxui::Color(0, 255, 0));
}

TEST_CASE("ToolBadgeStyle draws theme text on the tool color, derived where the theme sets none") {
    const auto themed = Theme::Parse(
        R"({"colors": {"tool": "#92b9db", "on_tool": "#1c2518", "background": "#ffffff"}})",
        ColorDepth::Truecolor);
    ftxui::Cell cell = RenderOneCell(ToolBadgeStyle(themed));
    CHECK_FALSE(cell.inverted);
    CHECK(cell.foreground_color == ftxui::Color(0x1c, 0x25, 0x18));   // on_tool wins
    CHECK(cell.background_color == ftxui::Color(0x92, 0xb9, 0xdb));

    const auto painted =
        Theme::Parse(R"({"colors": {"tool": "#4338ca", "background": "#ffffff"}})",
                     ColorDepth::Truecolor);
    CHECK(RenderOneCell(ToolBadgeStyle(painted)).foreground_color == ftxui::Color(255, 255, 255));

    // A transparent theme with no text role: never the terminal's default
    // foreground on the fill (1.4:1 on moss), nor anything else the theme
    // does not decide -- black or white, whichever reads on its tool color.
    const auto light_tool =
        Theme::Parse(R"({"colors": {"tool": "#92b9db"}})", ColorDepth::Truecolor);
    cell = RenderOneCell(ToolBadgeStyle(light_tool));
    CHECK_FALSE(cell.inverted);
    CHECK(cell.foreground_color == ftxui::Color(0, 0, 0));
    CHECK(cell.background_color == ftxui::Color(0x92, 0xb9, 0xdb));
    const auto dark_tool =
        Theme::Parse(R"({"colors": {"syntax_function": "#1e3a8a"}})", ColorDepth::Truecolor);
    CHECK(RenderOneCell(ToolBadgeStyle(dark_tool)).foreground_color == ftxui::Color(255, 255, 255));
    // No tool color at all: reverse video, still never a fill without text.
    CHECK(RenderOneCell(ToolBadgeStyle(Theme::Parse(R"({"colors": {}})", ColorDepth::Truecolor)))
              .inverted);
}

TEST_CASE("Muted is a theme color, never SGR dim") {
    const auto themed = Theme::Parse(
        R"({"colors": {"muted": "#010203", "system_message": "#040506"}})", ColorDepth::Truecolor);
    ftxui::Cell cell = RenderOneCell(Muted(themed));
    CHECK_FALSE(cell.dim);
    CHECK(cell.foreground_color == ftxui::Color(1, 2, 3));

    // No `muted` role: system_message stands in.
    const auto fallback =
        Theme::Parse(R"({"colors": {"system_message": "#040506"}})", ColorDepth::Truecolor);
    CHECK(RenderOneCell(Muted(fallback)).foreground_color == ftxui::Color(4, 5, 6));

    // Neither (NO_COLOR): plain text -- and an enclosing tint is left alone.
    const auto none = Theme::Parse(R"({"colors": {"muted": "#010203"}})", ColorDepth::None);
    cell = RenderOneCell(Muted(none) | ftxui::color(ftxui::Color(7, 8, 9)));
    CHECK_FALSE(cell.dim);
    CHECK(cell.foreground_color == ftxui::Color(7, 8, 9));
}

TEST_CASE("FillBackground fills only cells left at the default background") {
    using namespace ftxui;
    auto screen = Screen::Create(Dimension::Fixed(3), Dimension::Fixed(1));
    Render(screen, hbox({text("a"), text("b") | bgcolor(Color(0, 255, 0)), text("c")}) |
                       FillBackground(Color(1, 2, 3)));
    CHECK(screen.CellAt(0, 0).background_color == Color(1, 2, 3));
    CHECK(screen.CellAt(1, 0).background_color == Color(0, 255, 0));  // explicit bg wins
    CHECK(screen.CellAt(2, 0).background_color == Color(1, 2, 3));

    // Default is a no-op: a theme without `background` stays transparent.
    CHECK(RenderOneCell(FillBackground(Color::Default)).background_color == Color::Default);
}

namespace {

// WCAG relative luminance + contrast ratio, for the bundled-theme check below.
double Linearize(uint8_t channel) {
    const double s = channel / 255.0;
    return s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
}

double Luminance(const nlohmann::json& color) {
    const std::string hex = color.get<std::string>();
    const auto channel = [&](int offset) {
        return static_cast<uint8_t>(std::stoul(hex.substr(offset, 2), nullptr, 16));
    };
    return 0.2126 * Linearize(channel(1)) + 0.7152 * Linearize(channel(3)) +
           0.0722 * Linearize(channel(5));
}

double Contrast(const nlohmann::json& color, double background_luminance) {
    const double luminance = Luminance(color);
    const double hi = std::max(luminance, background_luminance);
    const double lo = std::min(luminance, background_luminance);
    return (hi + 0.05) / (lo + 0.05);
}

}  // namespace

// Every text-carrying role must stay legible on the terminal background family
// the theme is named for: a color picked against one background silently breaks
// on the other. Background/border roles are excluded -- they are surfaces, not
// text. Threshold 3.0: the WCAG large-text floor, which is the right bar for
// chat text on a terminal.
TEST_CASE("Bundled themes keep text roles legible on their background family") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    const char* kTextRoles[] = {
        "user_message",    "assistant_message", "thinking",      "system_message",
        "error",           "attention",         "syntax_keyword", "syntax_string",
        "syntax_comment",  "syntax_number",     "syntax_function", "syntax_type",
        "syntax_operator", "syntax_plain",      "banner_hint",   "banner_art",
        "working",         "row_focused",       "diff_added",    "diff_removed",
        "diff_hunk",       "muted",             "tool",          "success",
        "cursor",
    };
    const struct {
        const char* name;
        // The terminal backgrounds the theme is named for. Most themes pick
        // one family (dark vs black, light vs white); slate and moss are named
        // for *transparent dark* terminals, whose backdrop is whatever the
        // wallpaper shows through -- black up to a mid-dark #333333.
        std::vector<double> background_luminances;
    } kThemes[] = {{"dark", {0.0}},
                   {"light", {1.0}},
                   // The ported opencode themes (lucent-*): same test, same
                   // bar -- a conversion typo (an unresolved def reference, a
                   // leftover "transparent") would fail the parse outright.
                   {"lucent-crm", {0.0}},
                   {"lucent-crm-light", {1.0}},
                   {"lucent-grn", {0.0}},
                   {"lucent-grn-light", {1.0}},
                   // Themes for transparent dark terminal backgrounds.
                   {"slate", {0.0, Luminance("#333333")}},
                   {"moss", {0.0, Luminance("#333333")}}};

    for (const auto& entry : kThemes) {
        std::ifstream in(themes_dir / (std::string(entry.name) + ".json"));
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto doc = nlohmann::json::parse(contents.str());
        // A theme that paints its own canvas must also be legible on THAT.
        std::vector<double> backgrounds = entry.background_luminances;
        if (doc.at("colors").contains("background")) {
            backgrounds.push_back(Luminance(doc.at("colors").at("background")));
        }
        for (const char* role : kTextRoles) {
            for (const double background_luminance : backgrounds) {
                INFO(entry.name << " role " << role << " vs background luminance "
                                << background_luminance);
                REQUIRE(doc.at("colors").contains(role));
                CHECK(Contrast(doc.at("colors").at(role), background_luminance) >= 3.0);
            }
        }
    }
}

// The transparent themes paint no canvas, so they carry their own legibility
// against a typical dark terminal (#1e1e1e): body text at 7:1 (WCAG AAA) and
// every other text role at 4.5:1 (AA). Squeezing every role into one narrow
// band to also suit white backdrops is what made them unreadable before.
TEST_CASE("Transparent themes keep body text at 7:1 and other text at 4.5:1") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    const double terminal = Luminance("#1e1e1e");
    const char* kBodyRoles[] = {"assistant_message", "user_message", "syntax_plain"};
    for (const char* name : {"slate", "moss"}) {
        std::ifstream in(themes_dir / (std::string(name) + ".json"));
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        CHECK_FALSE(colors.contains("background"));
        for (const char* role : kBodyRoles) REQUIRE(colors.contains(role));
        for (const auto& [role, value] : colors.items()) {
            // Surfaces, not text. border_focused stays: headings fall back to it.
            // on_tool is text on the tool color, checked there (below).
            if (role == "status_bar_bg" || role == "border_unfocused" || role == "on_tool") {
                continue;
            }
            const bool body = std::find(std::begin(kBodyRoles), std::end(kBodyRoles), role) !=
                              std::end(kBodyRoles);
            INFO(name << " role " << role);
            CHECK(Contrast(value, terminal) >= (body ? 7.0 : 4.5));
        }
    }
}

// Secondary text sits below the system lines: `muted` (hints, footers,
// gutters) never stands out more than `system_message` on the theme's own
// canvas -- or, where it paints none, the terminal it is named for.
// lucent-grn had the two swapped, so its hints outshone its notices.
TEST_CASE("Bundled themes keep muted no more prominent than system_message") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    int themes = 0;
    for (const auto& file : std::filesystem::directory_iterator(themes_dir)) {
        if (file.path().extension() != ".json") continue;
        ++themes;
        std::ifstream in(file.path());
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        const std::string name = file.path().stem().string();
        INFO(name);
        // Without `muted` it falls back to system_message: equal by definition.
        if (!colors.contains("muted")) continue;
        REQUIRE(colors.contains("system_message"));
        const double canvas = colors.contains("background")
                                  ? Luminance(colors.at("background"))
                                  : name.find("light") != std::string::npos ? 1.0
                                                                            : Luminance("#1e1e1e");
        CHECK(Contrast(colors.at("muted"), canvas) <= Contrast(colors.at("system_message"), canvas));
    }
    CHECK(themes > 0);
}

// The tool badge (another session's question, marked in a prompt) is text
// on the tool color: on_tool, else background -- the role ToolBadgeStyle
// draws -- at 4.5:1 (WCAG AA) in every bundled theme.
TEST_CASE("Bundled themes keep the tool badge's text at 4.5:1 on the tool color") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    int themes = 0;
    for (const auto& file : std::filesystem::directory_iterator(themes_dir)) {
        if (file.path().extension() != ".json") continue;
        ++themes;
        std::ifstream in(file.path());
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        INFO(file.path().filename().string());
        const char* text_role = colors.contains("on_tool") ? "on_tool" : "background";
        REQUIRE(colors.contains(text_role));
        REQUIRE(colors.contains("tool"));
        CHECK(Contrast(colors.at(text_role), Luminance(colors.at("tool"))) >= 4.5);
    }
    CHECK(themes > 0);
}

// Every role the client and its bundled plugins read resolves in every
// bundled theme -- set, or through the fallback the call names -- so no
// text falls back to the terminal's default color on a fill of the theme's.
// `background` alone may be unset where it paints a fill: a theme for a
// transparent terminal leaves it out on purpose -- but not where it is read
// as text (`color(...)`), which is how the origin badge lost its contrast.
// Read from the sources, so a new role is checked the day it is first read.
TEST_CASE("Bundled themes define every color role the client and its plugins read") {
    const std::filesystem::path root = std::filesystem::path(MINIMAL_BUNDLED_DIR).parent_path();
    const std::regex call(R"re(ColorFor(?:Or)?\("([a-z_]+)"(?:,\s*"([a-z_]+)")?)re");
    // role -> each call's fallback ("" for a call that names none)
    std::map<std::string, std::set<std::string>> reads;
    const std::regex background_as_text(R"re(\bcolor\([^;]*?ColorFor(?:Or)?\("background")re");
    bool background_text = false;
    for (const char* dir : {"src/client", "plugins/client"}) {
        for (const auto& file : std::filesystem::recursive_directory_iterator(root / dir)) {
            const auto ext = file.path().extension();
            if (ext != ".cpp" && ext != ".hpp") continue;
            std::ifstream in(file.path());
            std::ostringstream source;
            source << in.rdbuf();
            const std::string text = source.str();
            background_text = background_text || std::regex_search(text, background_as_text);
            for (std::sregex_iterator it(text.begin(), text.end(), call), end; it != end; ++it) {
                reads[(*it)[1].str()].insert((*it)[2].matched ? (*it)[2].str() : "");
            }
        }
    }
    REQUIRE(reads.count("tool") == 1);   // the scan found the calls
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    int themes = 0;
    for (const auto& file : std::filesystem::directory_iterator(themes_dir)) {
        if (file.path().extension() != ".json") continue;
        ++themes;
        std::ifstream in(file.path());
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        for (const auto& [role, fallbacks] : reads) {
            if (role == "background" && !background_text) continue;
            INFO(file.path().filename().string() << ": " << role);
            // Set, or every call that reads it names a fallback that is.
            const bool resolved =
                colors.contains(role) ||
                std::all_of(fallbacks.begin(), fallbacks.end(), [&](const std::string& fallback) {
                    return !fallback.empty() && colors.contains(fallback);
                });
            CHECK(resolved);
        }
    }
    CHECK(themes > 0);
}

// The chrome roles exist so chrome stops borrowing colors that already mean
// something: a tool header the same hue as your own turns, a row cursor the
// same hue as "act on this".
TEST_CASE("Bundled themes keep chrome roles distinct from the roles they replace") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    for (const auto& file : std::filesystem::directory_iterator(themes_dir)) {
        if (file.path().extension() != ".json") continue;
        std::ifstream in(file.path());
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        INFO(file.path().filename().string());
        CHECK(colors.at("tool") != colors.at("user_message"));
        CHECK(colors.at("tool") != colors.at("syntax_function"));
        CHECK(colors.at("cursor") != colors.at("attention"));
    }
}

TEST_CASE("ColorForOr falls back to the older role only when the new one is unset") {
    const auto with = Theme::Parse(R"({"colors": {"tool": "#010203", "syntax_function": "#ffffff"}})",
                                   ColorDepth::Truecolor);
    CHECK(with.ColorForOr("tool", "syntax_function") == ftxui::Color(1, 2, 3));
    const auto without =
        Theme::Parse(R"({"colors": {"syntax_function": "#ffffff"}})", ColorDepth::Truecolor);
    CHECK(without.ColorForOr("tool", "syntax_function") == ftxui::Color(255, 255, 255));
    CHECK(without.ColorForOr("tool", "nope") == ftxui::Color::Default);
}

// Two syntax categories sharing a color are one category on screen (the
// lucent-*-light ports had functions == types and strings == operators).
// syntax_plain is exempt: operators commonly share the plain color.
TEST_CASE("Bundled themes give every syntax category its own color") {
    const std::filesystem::path themes_dir = std::filesystem::path(MINIMAL_BUNDLED_DIR) / "themes";
    const char* kSyntaxRoles[] = {"syntax_keyword",  "syntax_string", "syntax_comment",
                                  "syntax_number",   "syntax_function", "syntax_type",
                                  "syntax_operator"};
    for (const auto& file : std::filesystem::directory_iterator(themes_dir)) {
        if (file.path().extension() != ".json") continue;
        std::ifstream in(file.path());
        REQUIRE(in.good());
        std::ostringstream contents;
        contents << in.rdbuf();
        const auto colors = nlohmann::json::parse(contents.str()).at("colors");
        for (std::size_t a = 0; a < std::size(kSyntaxRoles); ++a) {
            for (std::size_t b = a + 1; b < std::size(kSyntaxRoles); ++b) {
                INFO(file.path().filename().string() << ": " << kSyntaxRoles[a] << " vs "
                                                     << kSyntaxRoles[b]);
                CHECK(colors.at(kSyntaxRoles[a]) != colors.at(kSyntaxRoles[b]));
            }
        }
    }
}

}  // namespace minimal::client
