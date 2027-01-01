#include "streaming_markdown_view.hpp"

#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "markdown_renderer.hpp"
#include "md4c_engine.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/sdk/theme.hpp"

namespace minimal::client::markdown_md4c {

namespace {

// The render callback is a counter and a recorder; what matters here is WHEN
// re-parsing happens, not what it produces.
struct FakeRenderer {
    int calls = 0;
    std::string last_text;
    ftxui::Element operator()(std::string_view text) {
        ++calls;
        last_text = std::string(text);
        return ftxui::text(std::string(text));
    }
};

struct Fixture {
    std::chrono::steady_clock::time_point now{};
    std::shared_ptr<FakeRenderer> renderer = std::make_shared<FakeRenderer>();
    // What the view asked the host for: a frame after each delay.
    std::vector<std::chrono::milliseconds> redraws;
    StreamingMarkdownView view{[renderer = renderer](std::string_view text) {
                                   return (*renderer)(text);
                               },
                               [this] { return now; },
                               [this](std::chrono::milliseconds delay) { redraws.push_back(delay); }};

    void Advance(std::chrono::milliseconds delta) { now += delta; }
};

}  // namespace

TEST_CASE("StreamingMarkdownView renders immediately, then debounces") {
    Fixture f;
    f.view.AppendDelta("hello");
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    // Deltas within the debounce window must not reparse: they arrive per
    // token and parsing is O(buffer).
    f.view.AppendDelta(" world");
    f.Advance(std::chrono::milliseconds(50));
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    // Past the debounce with new text: reparse, and the new text is in it.
    f.Advance(kMarkdownReparseDebounce);
    f.view.Render();
    CHECK(f.renderer->calls == 2);
    CHECK(f.renderer->last_text == "hello world");
}

TEST_CASE("StreamingMarkdownView does not reparse unchanged text") {
    Fixture f;
    f.view.AppendDelta("static");
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    // Time passing without new deltas is not a reason to reparse.
    f.Advance(std::chrono::seconds(10));
    f.view.Render();
    CHECK(f.renderer->calls == 1);
}

TEST_CASE("Finalize reparses authoritatively regardless of the debounce") {
    Fixture f;
    f.view.AppendDelta("**unclosed");
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    f.view.AppendDelta(" still streaming");
    f.view.Finalize();  // no time advance: the debounce must not block this
    CHECK(f.view.finalized());
    CHECK(f.renderer->calls == 2);
    CHECK(f.renderer->last_text == "**unclosed still streaming");

    // Finalized views never reparse again, even with time passing --
    // PROVIDED no further delta arrives (see the next test case for what
    // happens when one does).
    f.Advance(std::chrono::seconds(60));
    f.view.Render();
    CHECK(f.renderer->calls == 2);
}

// A1: a turn has as many content blocks as the model emits (thinking, text,
// a tool call, more text, ...), and Finalize() marks a BLOCK boundary, not
// the turn's end. AppendDelta used to drop input arriving after Finalize()
// (with a warning) and Render() returned the frozen element forever after --
// so the first content_block_stop of a turn froze the live view for
// everything the model streamed afterward, recovering only once the turn
// ended and the post-turn scrollback fetch swapped in the persisted rows.
TEST_CASE("AppendDelta after Finalize resumes the view instead of freezing it") {
    Fixture f;
    f.view.AppendDelta("block one");
    f.view.Finalize();
    CHECK(f.view.finalized());
    CHECK(f.renderer->calls == 1);

    // A later block's text must reach the renderer, not be silently dropped
    // -- eventually: has_rendered_ is already true from the first Finalize,
    // so this delta falls under the ordinary debounce (like any other
    // post-first-render delta), not the "first render is immediate"
    // bypass. Before the fix this never happened AT ALL, however long you
    // waited -- AppendDelta discarded the text outright once finalized_.
    f.view.AppendDelta(" block two");
    CHECK_FALSE(f.view.finalized());
    f.Advance(kMarkdownReparseDebounce);
    f.view.Render();
    CHECK(f.renderer->calls == 2);
    CHECK(f.renderer->last_text == "block one block two");

    // The second block's own Finalize is the authoritative reparse of
    // everything accumulated across BOTH blocks, exactly like the first.
    f.view.Finalize();
    CHECK(f.view.finalized());
    CHECK(f.renderer->calls == 3);
    CHECK(f.renderer->last_text == "block one block two");
}

// B2: md4c reparses the WHOLE accumulated buffer every tick (no incremental
// API), so a fixed 120 ms cadence spends a growing share of every frame
// budget as a message grows. EffectiveDebounce widens the interval instead.
TEST_CASE("EffectiveDebounce holds the floor below the threshold, "
          "scales and clamps above it") {
    using namespace std::chrono_literals;
    CHECK(StreamingMarkdownView::EffectiveDebounce(0) == kMarkdownReparseDebounce);
    CHECK(StreamingMarkdownView::EffectiveDebounce(kMarkdownReparseScaleThresholdBytes) ==
         kMarkdownReparseDebounce);

    // 1 ms per 64 bytes past the threshold.
    const auto over = kMarkdownReparseScaleThresholdBytes + 640;
    CHECK(StreamingMarkdownView::EffectiveDebounce(over) ==
         kMarkdownReparseDebounce + 10ms);

    // Never exceeds the cap, however large the buffer.
    CHECK(StreamingMarkdownView::EffectiveDebounce(10'000'000) ==
         kMaxMarkdownReparseDebounce);
}

// The scaling is WIRED, not just computed: a large buffer's Render() must
// actually wait longer than kReparseDebounce before reparsing again.
TEST_CASE("Render honors the scaled debounce for a large buffer") {
    Fixture f;
    const std::string big(kMarkdownReparseScaleThresholdBytes + 6400, 'x');
    f.view.AppendDelta(big);
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    f.view.AppendDelta("more");
    f.Advance(kMarkdownReparseDebounce);   // the FLOOR: not enough now
    f.view.Render();
    CHECK(f.renderer->calls == 1);

    // 6400 bytes over the threshold -> +100 ms over the floor (1 ms/64 B).
    f.Advance(std::chrono::milliseconds(100));
    f.view.Render();
    CHECK(f.renderer->calls == 2);
}

// A burst of deltas that PAUSES wakes the pump once, for its last delta; if
// the debounce had not closed by that render, nothing else brings the frame
// that reparses -- so the view asks the host for it, timed to the window.
TEST_CASE("a declined reparse asks for the frame that will do it") {
    Fixture f;
    // The first-ever render is immediate (no debounce to wait on): no ask.
    f.view.AppendDelta("hello");
    f.view.Render();
    CHECK(f.redraws.empty());

    // Text landed inside the window: a frame when it closes.
    f.Advance(std::chrono::milliseconds(30));
    f.view.AppendDelta(" world");
    f.view.Render();
    REQUIRE(f.redraws.size() == 1);
    CHECK(f.redraws[0] == kMarkdownReparseDebounce - std::chrono::milliseconds(30));

    // Once it reparses, nothing more is asked.
    f.Advance(kMarkdownReparseDebounce);
    f.view.Render();
    CHECK(f.redraws.size() == 1);
    // Unchanged text asks for nothing either.
    f.view.Render();
    CHECK(f.redraws.size() == 1);
}

TEST_CASE("Invalidate drops the cached element, finalized or not", "[markdown]") {
    Fixture f;
    f.view.AppendDelta("hello");
    f.view.Finalize();
    REQUIRE(f.renderer->calls == 1);
    f.view.Render();
    CHECK(f.renderer->calls == 1);
    f.view.Invalidate();
    f.view.Render();
    CHECK(f.renderer->calls == 2);
}

TEST_CASE("the debounce runs from the end of a slow reparse", "[markdown]") {
    // Timed from its start, a parse slower than the debounce left the window
    // already closed: every dirty frame reparsed.
    auto now = std::chrono::steady_clock::time_point{};
    int calls = 0;
    StreamingMarkdownView view(
        [&](std::string_view text) {
            ++calls;
            now += kMarkdownReparseDebounce * 2;   // the parse itself
            return ftxui::text(std::string(text));
        },
        [&] { return now; });
    view.AppendDelta("a");
    view.Render();
    REQUIRE(calls == 1);
    view.AppendDelta("b");
    view.Render();
    CHECK(calls == 1);
}

namespace {

std::vector<std::string> Rows(const ftxui::Element& element, int width, int height) {
    ftxui::Screen screen(width, height);
    ftxui::Render(screen, element);
    std::vector<std::string> rows;
    for (int y = 0; y < screen.dimy(); ++y) {
        std::string row;
        for (int x = 0; x < screen.dimx(); ++x) {
            const std::string& cell = screen.PixelAt(x, y).character;
            row += cell.empty() ? " " : cell;
        }
        while (!row.empty() && row.back() == ' ') row.pop_back();
        rows.push_back(row);
    }
    return rows;
}

}  // namespace

TEST_CASE("the md4c stream repaints a finalized block in a swapped theme", "[markdown]") {
    // The host swaps a theme's contents in place; the finalized block kept
    // the element built under the old palette.
    Theme theme = Theme::Parse(R"({"name":"a","colors":{"syntax_string":"#ff0000"}})",
                               ColorDepth::Truecolor);
    plugins::MarkdownEngineRegistry engines;
    RegisterEngine(engines, nullptr, nullptr);
    auto stream = engines.get()->MakeStream();
    stream->AppendDelta("`code`");
    stream->Finalize();
    const auto color_of_code = [&] {
        ftxui::Screen screen(20, 1);
        ftxui::Render(screen, stream->Render(theme));
        int x = 0;
        while (x < screen.dimx() && screen.PixelAt(x, 0).character != "c") ++x;
        REQUIRE(x < screen.dimx());
        return screen.PixelAt(x, 0).foreground_color;
    };
    CHECK(color_of_code() == theme.ColorFor("syntax_string"));
    theme = Theme::Parse(R"({"name":"b","colors":{"syntax_string":"#00ff00"}})",
                         ColorDepth::Truecolor);
    CHECK(color_of_code() == theme.ColorFor("syntax_string"));
}

TEST_CASE("an empty first render does not hold the first text for a debounce", "[markdown]") {
    Fixture f;
    f.view.Render();   // the row drawn before any token arrived
    REQUIRE(f.renderer->calls == 1);
    f.view.AppendDelta("hello");
    f.view.Render();   // no time advance
    CHECK(f.renderer->calls == 2);
    CHECK(f.renderer->last_text == "hello");
}

TEST_CASE("a Finalize whose render throws is not final", "[markdown]") {
    bool fail = false;
    int calls = 0;
    std::chrono::steady_clock::time_point now{};
    StreamingMarkdownView view(
        [&](std::string_view text) {
            ++calls;
            if (fail) throw std::runtime_error("render failed");
            return ftxui::text(std::string(text));
        },
        [&] { return now; }, {});
    view.AppendDelta("a");
    view.Render();
    view.AppendDelta("b");
    fail = true;
    CHECK_THROWS(view.Finalize());
    fail = false;
    now += kMaxMarkdownReparseDebounce;
    view.Render();   // not the frozen "a": the text is reparsed
    CHECK(calls == 3);
}

TEST_CASE("the md4c stream keeps a Finalize a delta overtook", "[markdown]") {
    // A delta between Finalize and the next Render cancelled the
    // authoritative reparse: the frame showed the debounced element.
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    plugins::MarkdownEngineRegistry engines;
    RegisterEngine(engines, nullptr, nullptr);
    auto stream = engines.get()->MakeStream();
    stream->AppendDelta("one");
    (void)stream->Render(theme);
    stream->AppendDelta(" two");
    stream->Finalize();
    stream->AppendDelta(" three");
    ftxui::Screen screen(30, 1);
    ftxui::Render(screen, stream->Render(theme));   // within the debounce
    CHECK(screen.ToString().find("one two three") != std::string::npos);
}

TEST_CASE("the md4c renderer keeps a control-character entity literal", "[markdown]") {
    // &#10; decoded to a newline inside a cell, which breaks the drawn row.
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    const MarkdownRenderer renderer(&theme, nullptr);
    const auto rows = Rows(renderer.Render("a&#10;b &#27;c"), 40, 3);
    CHECK(rows[0].find("&#10;") != std::string::npos);
    CHECK(rows[0].find("&#27;") != std::string::npos);
    CHECK(rows[1].find('b') == std::string::npos);   // nothing moved to a row of its own
}

TEST_CASE("the md4c renderer breaks words at a tab or an inline HTML newline", "[markdown]") {
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    const MarkdownRenderer renderer(&theme, nullptr);
    CHECK(Rows(renderer.Render("alpha\tbeta"), 40, 1)[0] == "alpha beta");
    CHECK(Rows(renderer.Render("x <span\nclass=\"k\"> y"), 40, 1)[0].find("<span class") !=
          std::string::npos);
}

TEST_CASE("the md4c renderer prints a link target only when it adds one", "[markdown]") {
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    const MarkdownRenderer renderer(&theme, nullptr);
    CHECK(Rows(renderer.Render("[x]() end"), 40, 1)[0] == "x end");
    CHECK(Rows(renderer.Render("<a@b.io> end"), 40, 1)[0] == "a@b.io end");
    // Its entities decoded, as the link text's are.
    CHECK(Rows(renderer.Render("[q](https://h/?a=1&amp;b=2)"), 60, 1)[0] ==
          "q <https://h/?a=1&b=2>");
}

TEST_CASE("a typed message keeps the indent of a line opening with markup", "[markdown]") {
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    const MarkdownRenderer renderer(&theme, nullptr);
    plugins::MarkdownOptions options;
    options.keep_indent = true;
    const auto rows = Rows(renderer.Render("top\n   **bold** rest\n  `code` rest", options), 40, 3);
    CHECK(rows[1] == "   bold rest");
    CHECK(rows[2] == "  code rest");
}

TEST_CASE("the md4c renderer keeps a fence's trailing blank line", "[markdown]") {
    const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    const MarkdownRenderer renderer(&theme, nullptr);
    const auto rows = Rows(renderer.Render("```\na\n\n```\n"), 40, 4);
    int ruled = 0;
    for (const auto& row : rows) ruled += row.find("\u258F") != std::string::npos ? 1 : 0;
    CHECK(ruled == 2);   // "a" and the blank line under it
}

}  // namespace minimal::client::markdown_md4c
