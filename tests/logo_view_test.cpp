// The logo start view at a chosen terminal width: which wordmark size a
// width gets, the plain-text fallback, the `#`'s colour span, and which
// banner a config gets (the wordmark by default, block styles when listed or
// when the text is not the wordmark's).
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>
#include <nlohmann/json.hpp>

#include "logo_view.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/common/utf8.hpp"
#include "wordmark_art.hpp"

using minimal::client::ColorDepth;
using minimal::client::Theme;
using namespace minimal::logo;

namespace {

constexpr int kScreenRows = 24;

const Theme& TestTheme() {
    static const Theme theme = Theme::Parse(
        R"({"name":"t","colors":{"error":"#f87171","banner_art":"#22c55e","banner_hint":"#888888"}})",
        ColorDepth::Truecolor);
    return theme;
}

struct Rendered {
    ftxui::Screen screen;
    std::vector<std::string> lines;  // one per screen row, a cell per code point
};

Rendered RenderAt(const LogoConfig& config, int columns) {
    const LogoStartView view(config, 1, [columns] { return columns; });
    Rendered out{ftxui::Screen(columns, kScreenRows), {}};
    ftxui::Render(out.screen, view.Render("session", TestTheme()));
    for (int y = 0; y < out.screen.dimy(); ++y) {
        std::string line;
        for (int x = 0; x < out.screen.dimx(); ++x) {
            const auto& cell = out.screen.PixelAt(x, y).character;
            line += cell.empty() ? " " : cell;
        }
        out.lines.push_back(std::move(line));
    }
    return out;
}

bool HasBraille(const std::string& line) {
    // U+2800..U+28FF encode as E2 A0..A3 xx.
    for (std::size_t i = 0; i + 1 < line.size(); ++i) {
        const auto lead = static_cast<unsigned char>(line[i]);
        const auto next = static_cast<unsigned char>(line[i + 1]);
        if (lead == 0xE2 && next >= 0xA0 && next <= 0xA3) return true;
    }
    return false;
}

int BrailleRows(const Rendered& rendered) {
    int rows = 0;
    for (const auto& line : rendered.lines) rows += HasBraille(line) ? 1 : 0;
    return rows;
}

std::string AllText(const Rendered& rendered) {
    std::string text;
    for (const auto& line : rendered.lines) text += line + "\n";
    return text;
}

}  // namespace

TEST_CASE("logo wordmark: the generated sizes are uniform blocks, largest first", "[logo]") {
    std::size_t previous = SIZE_MAX;
    for (const auto& art : kWordmarkSizes) {
        INFO("width " << art.width);
        CHECK(art.width < previous);
        previous = art.width;
        REQUIRE(art.hash_end > 0);
        REQUIRE(art.hash_end < art.width);
        for (const std::string_view row : art.rows) {
            CHECK(minimal::common::CountCodePoints(row) == art.width);
        }
    }
}

TEST_CASE("logo wordmark: the largest size that fits with the margin", "[logo]") {
    const auto& sizes = kWordmarkSizes;
    const int large = static_cast<int>(sizes[0].width);
    const int medium = static_cast<int>(sizes[1].width);
    const int small = static_cast<int>(sizes[2].width);

    // Exact fit (width plus the two margin columns) takes the size; one
    // column short drops to the next.
    CHECK(FitWordmark(large + 2) == &sizes[0]);
    CHECK(FitWordmark(large + 1) == &sizes[1]);
    CHECK(FitWordmark(medium + 2) == &sizes[1]);
    CHECK(FitWordmark(medium + 1) == &sizes[2]);
    CHECK(FitWordmark(small + 2) == &sizes[2]);
    CHECK(FitWordmark(small + 1) == nullptr);
    CHECK(FitWordmark(1000) == &sizes[0]);
    // The margin guard: nothing fits a terminal no wider than the margin.
    for (const int columns : {-1, 0, 1, 2}) CHECK(FitWordmark(columns) == nullptr);
}

TEST_CASE("logo view: the default config draws the wordmark sized to the terminal", "[logo]") {
    const LogoConfig config;   // what ParseConfig({}) gives
    for (const auto& art : kWordmarkSizes) {
        const int columns = static_cast<int>(art.width) + 2;
        INFO("columns " << columns);
        CHECK(BrailleRows(RenderAt(config, columns)) == static_cast<int>(art.rows.size()));
        CHECK(BrailleRows(RenderAt(config, columns - 1)) <
              static_cast<int>(art.rows.size()));
    }
    // The common terminal widths.
    CHECK(BrailleRows(RenderAt(config, 80)) == 6);
    CHECK(BrailleRows(RenderAt(config, 100)) == 6);
    CHECK(BrailleRows(RenderAt(config, 120)) == 8);
}

TEST_CASE("logo view: a terminal too narrow for any wordmark reads '# minimal_'", "[logo]") {
    const LogoConfig config;
    const int columns = static_cast<int>(kWordmarkSizes[2].width) + 1;
    const auto rendered = RenderAt(config, columns);
    CHECK(BrailleRows(rendered) == 0);
    bool found = false;
    for (int y = 0; y < kScreenRows; ++y) {
        const auto at = rendered.lines[static_cast<std::size_t>(y)].find("# minimal_");
        if (at == std::string::npos) continue;
        found = true;
        // The line is ASCII up to the match: byte offset == cell.
        const int x = static_cast<int>(at);
        CHECK(rendered.screen.PixelAt(x, y).foreground_color == TestTheme().ColorFor("error"));
        CHECK(rendered.screen.PixelAt(x + 2, y).foreground_color ==
              TestTheme().ColorFor("banner_art"));
    }
    CHECK(found);
}

TEST_CASE("logo view: the wordmark's '#' cells are the error colour, the rest the art's",
          "[logo]") {
    const LogoConfig config;
    for (const auto& art : kWordmarkSizes) {
        const int columns = static_cast<int>(art.width) + 2;
        INFO("columns " << columns);
        const auto rendered = RenderAt(config, columns);
        int rows_seen = 0;
        for (const std::string_view row : art.rows) {
            for (int y = 0; y < kScreenRows; ++y) {
                const auto& line = rendered.lines[static_cast<std::size_t>(y)];
                const auto at = line.find(row);
                if (at == std::string::npos) continue;
                ++rows_seen;
                const int left =
                    static_cast<int>(minimal::common::CountCodePoints(line.substr(0, at)));
                const int split = left + static_cast<int>(art.hash_end);
                for (int x = left; x < left + static_cast<int>(art.width); ++x) {
                    INFO("row " << y << " cell " << x - left);
                    CHECK(rendered.screen.PixelAt(x, y).foreground_color ==
                          TestTheme().ColorFor(x < split ? "error" : "banner_art"));
                }
                break;
            }
        }
        CHECK(rows_seen == static_cast<int>(art.rows.size()));
    }
}

TEST_CASE("logo view: listed block styles draw generated art, not the wordmark", "[logo]") {
    const auto config = ParseConfig({{"styles", {"blocks", "noise"}}});
    CHECK(config.styles == std::vector<std::string>{"blocks", "noise"});
    const auto rendered = RenderAt(config, 120);
    CHECK(BrailleRows(rendered) == 0);
    CHECK(AllText(rendered).find("# minimal_") == std::string::npos);
    CHECK(AllText(rendered).find("MINIMAL v") != std::string::npos);
}

TEST_CASE("logo view: no styles configured means the wordmark; unknown names are dropped",
          "[logo]") {
    CHECK(ParseConfig(nlohmann::json::object()).styles.empty());
    CHECK(BrailleRows(RenderAt(ParseConfig(nlohmann::json::object()), 120)) == 8);
    // Validation knows the wordmark and every block style; a list of only
    // unknown names is the default again.
    CHECK(ParseConfig({{"styles", {"wordmark", "hex", "nope"}}}).styles ==
          std::vector<std::string>{"wordmark", "hex"});
    const auto unknown_only = ParseConfig({{"styles", {"nope"}}});
    CHECK(unknown_only.styles.empty());
    CHECK(BrailleRows(RenderAt(unknown_only, 120)) == 8);
}

TEST_CASE("logo view: a custom text skips the wordmark for block styles", "[logo]") {
    for (const auto& styles : {nlohmann::json::array(), nlohmann::json::array({"wordmark"}),
                               nlohmann::json::array({"wordmark", "solid"})}) {
        INFO("styles " << styles.dump());
        auto json = nlohmann::json{{"text", "mini"}};
        if (!styles.empty()) json["styles"] = styles;
        const auto rendered = RenderAt(ParseConfig(json), 120);
        CHECK(BrailleRows(rendered) == 0);
        const auto text = AllText(rendered);
        CHECK(text.find("# mini") == std::string::npos);
        // Generated art: the five glyph rows between the byline (the line
        // after the title) and the hint, where the fallback has one word.
        std::size_t title = 0;
        std::size_t hint = 0;
        for (std::size_t y = 0; y < rendered.lines.size(); ++y) {
            if (rendered.lines[y].find("MINIMAL v") != std::string::npos) title = y;
            if (rendered.lines[y].find("typing") != std::string::npos) hint = y;
        }
        int art_rows = 0;
        for (std::size_t y = title + 2; y < hint; ++y) {
            if (rendered.lines[y].find_first_not_of(' ') != std::string::npos) ++art_rows;
        }
        CHECK(art_rows == 5);
    }
    // Explicitly the solid style: '#' cells only.
    const auto solid = RenderAt(ParseConfig({{"text", "mini"}, {"styles", {"wordmark", "solid"}}}), 120);
    CHECK(AllText(solid).find("# #") != std::string::npos);
}

TEST_CASE("logo config: a charset drops spaces and ill-formed UTF-8", "[logo][regression]") {
    // A space draws nothing in a glyph cell; an overlong form or an encoded
    // surrogate passed the lenient check and reached the frame invalid.
    nlohmann::json config = {{"charset", std::string("x y\xC0\xAF\xED\xA0\x80z")}};
    CHECK(ParseConfig(config).charset == "xyz");
}

TEST_CASE("logo config: a charset drops every one-column blank, not just the space",
          "[logo][regression]") {
    nlohmann::json config = {{"charset", "x\u00A0y\u2800z\u2003"}};
    CHECK(ParseConfig(config).charset == "xyz");
}
