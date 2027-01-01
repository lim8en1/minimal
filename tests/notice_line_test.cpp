// The bundled notice line (plugins/client/notice-line): what it draws from the
// model core hands it, and the close target it reports for core to hit-test.

#include <string>

#include <catch2/catch_test_macros.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "notice_line.hpp"

using minimal::client::CommandNotice;
using minimal::client::Theme;
namespace plugins = minimal::client::plugins;

namespace {

const Theme& TestTheme() {
    static const auto theme =
        Theme::Parse(R"({"name":"t","colors":{}})", minimal::client::ColorDepth::Truecolor);
    return theme;
}

CommandNotice Notice(std::string message, bool is_error) {
    CommandNotice notice;
    notice.message = std::move(message);
    notice.is_error = is_error;
    return notice;
}

}  // namespace

TEST_CASE("notice line: nothing to show draws nothing", "[notice_line]") {
    minimal::client::notice_line::Line line;
    plugins::NoticeLineHits hits;
    CHECK(line.Render({}, TestTheme(), hits) == nullptr);
    CHECK_FALSE(hits.close_drawn);
}

TEST_CASE("notice line: the persistent notice carries an [x] core can hit", "[notice_line]") {
    minimal::client::notice_line::Line line;
    plugins::NoticeLineModel model;
    model.persistent = Notice("gateway error: 502", /*is_error=*/true);
    model.temporary = Notice("copied the reply", /*is_error=*/false);
    plugins::NoticeLineHits hits;
    const auto element = line.Render(model, TestTheme(), hits);
    REQUIRE(element != nullptr);
    const std::string frame = minimal::testing::RenderElement(element, 60, 10);

    // Persistent above temporary; the [x] on the persistent line only.
    const int error_row = minimal::testing::ScreenLineOf(frame, "gateway error: 502");
    const int temp_row = minimal::testing::ScreenLineOf(frame, "copied the reply");
    REQUIRE(error_row >= 0);
    REQUIRE(temp_row > error_row);
    CHECK(minimal::testing::ScreenLineOf(frame, "[x]") == error_row);

    // The reported box is where the [x] was laid out.
    REQUIRE(hits.close_drawn);
    CHECK(hits.CloseAt(hits.close->x_min, error_row));
    CHECK_FALSE(hits.CloseAt(0, temp_row));
}

TEST_CASE("notice line: a temporary notice alone has no close target", "[notice_line]") {
    minimal::client::notice_line::Line line;
    plugins::NoticeLineModel model;
    model.temporary = Notice("first line\nsecond line", /*is_error=*/false);
    plugins::NoticeLineHits hits;
    const std::string frame =
        minimal::testing::RenderElement(line.Render(model, TestTheme(), hits), 60, 10);
    // One row per line of the message, not one row drawn over the next.
    CHECK(minimal::testing::ScreenLineOf(frame, "second line") ==
          minimal::testing::ScreenLineOf(frame, "first line") + 1);
    CHECK(frame.find("[x]") == std::string::npos);
    CHECK_FALSE(hits.close_drawn);
}

// render.hpp: a persistent notice stays visible with a click target until
// core drops it -- an empty message too.
TEST_CASE("notice line: an empty persistent notice still draws its [x]", "[notice_line]") {
    minimal::client::notice_line::Line line;
    plugins::NoticeLineModel model;
    model.persistent = Notice("", /*is_error=*/true);
    plugins::NoticeLineHits hits;
    const std::string frame =
        minimal::testing::RenderElement(line.Render(model, TestTheme(), hits), 60, 10);
    CHECK(frame.find("[x]") != std::string::npos);
    CHECK(hits.close_drawn);
}

TEST_CASE("notice line: the [x] hits only on its own row when the first line wraps",
          "[notice_line][regression]") {
    minimal::client::notice_line::Line line;
    plugins::NoticeLineModel model;
    std::string message;
    for (int k = 0; k < 20; ++k) message += "word" + std::to_string(k) + " ";
    model.persistent = Notice(message, /*is_error=*/true);
    plugins::NoticeLineHits hits;
    const auto element = line.Render(model, TestTheme(), hits);
    REQUIRE(element != nullptr);
    const std::string frame = minimal::testing::RenderElement(element, 40, 10);
    const int x_row = minimal::testing::ScreenLineOf(frame, "[x]");
    REQUIRE(x_row >= 0);
    REQUIRE(minimal::testing::ScreenLineOf(frame, "\u21aa") > x_row);   // it did wrap
    REQUIRE(hits.close_drawn);
    CHECK(hits.close->y_min == x_row);
    CHECK(hits.close->y_max == x_row);
    CHECK_FALSE(hits.CloseAt(hits.close->x_min, x_row + 1));
}

TEST_CASE("notice line: a token wider than the line wraps whole, the indent kept",
          "[notice_line][regression]") {
    // paragraph() broke only at spaces: a long path lost its tail -- the
    // useful part of an error -- at the edge, and the leading space folded.
    minimal::client::notice_line::Line line;
    plugins::NoticeLineModel model;
    const std::string token(90, 'z');
    model.temporary = Notice("/" + token + "\r\n\tnext", /*is_error=*/true);
    plugins::NoticeLineHits hits;
    const std::string frame =
        minimal::testing::RenderElement(line.Render(model, TestTheme(), hits), 40, 10);
    INFO(frame);
    std::size_t zs = 0;
    for (const char c : frame) zs += c == 'z' ? 1 : 0;
    CHECK(zs == token.size());
    CHECK(frame.rfind(" /z", 0) == 0);          // the first row keeps its space
    CHECK(frame.find("     next") != std::string::npos);   // " " + a tab to column 4
}
