// Chat scrolling tests: the line-granular minimal::client::chat_view::ScrollRegion (chat_scroll_region.hpp)
// and ChatView's line offsets. The scheme this replaced -- one focus() marker
// per render CHUNK under FTXUI's yframe -- had two proven-bad properties this
// file pins down the fixes for:
//   * yframe CENTERS the focused element, so each step overshot to mid-viewport
//     and a chunk taller than the viewport (dense thinking prose wraps far past
//     its 20-source-line cap) leapt several screens per wheel tick;
//   * the row cursor (chat.row_up/chat.row_down) hijacked the focus anchor, so
//     every wheel tick was silently ignored until PageDown cleared the cursor.
//
// Assertions read the rendered frame's "line-NN" sentinels: the visible NN set
// IS the scroll window, so movement, clamping and granularity are all directly
// observable without a terminal.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "md4c_engine.hpp"
#include "chat_renderers_fixture.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"

#include "minimal/client/sdk/chat_model.hpp"
#include "minimal/client/plugins/core_registrations.hpp"
#include "minimal/client/plugins/attention_state.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/sdk/client_registries.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/state.hpp"
#include "chat_scroll_region.hpp"
#include "chat_view_fixture.hpp"

using namespace minimal::client;
using namespace minimal_test;
using namespace minimal::testing;
namespace ftx = ftxui;
namespace v1 = minimal::v1;

namespace {

Theme TestTheme() {
    return Theme::Parse(R"({"name":"test","colors":{}})", ColorDepth::Truecolor);
}

v1::StoredMessage StoredUserText(int64_t seq, const std::string& text) {
    v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(v1::ROLE_USER);
    auto* block = stored.mutable_message()->add_content();
    block->mutable_text()->set_text(text);
    return stored;
}

// One message of `count` distinct single-screen lines ("line-00" ...), no
// blank lines: paragraph() maps source lines 1:1 onto screen rows (nothing
// wraps at the test width), so the visible line numbers are an exact scroll
// readout. One row also means one spacer and one label -- a wheel tick's
// 3-line step is measurable against the line numbers alone.
SessionState::Snapshot SnapshotWithNumberedLines(const std::string& session_id,
                                                 uint64_t version, int count) {
    std::string text;
    for (int i = 0; i < count; ++i) {
        if (i > 0) text += '\n';
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        text += buf;
    }
    SessionState::Snapshot snap;
    snap.session_id = session_id;
    snap.transcript_version = version;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{StoredUserText(1, text)});
    return snap;
}

// Every "<prefix>-NN" sentinel visible in the frame.
std::set<int> VisibleLines(const std::string& frame, const std::string& prefix = "line-") {
    std::set<int> seen;
    for (std::size_t pos = frame.find(prefix); pos != std::string::npos;
         pos = frame.find(prefix, pos + 1)) {
        const std::string digits = frame.substr(pos + prefix.size(), 2);
        if (digits.size() == 2 && std::isdigit(static_cast<unsigned char>(digits[0])) &&
            std::isdigit(static_cast<unsigned char>(digits[1]))) {
            seen.insert(std::stoi(digits));
        }
    }
    return seen;
}

int LowestVisibleLine(const std::string& frame) {
    const auto seen = VisibleLines(frame);
    return seen.empty() ? -1 : *seen.begin();
}

// The row cursor's gutter bar drawn at a line START (the vscroll_indicator
// draws the same glyph at the frame's right edge, so a raw find() would
// false-positive on any scrolled frame).
bool AnyLineStartsWithCursor(const std::string& frame) {
    std::size_t start = 0;
    while (start <= frame.size()) {
        const std::size_t end = frame.find('\n', start);
        std::string line =
            frame.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // ┃ (U+2503) is multi-byte in UTF-8; compare bytes, not a char literal.
        if (line.rfind("\u2503", 0) == 0) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

// The gate (kWheelGateMs) drops wheel ticks closer together than ~30ms; a
// tick spaced past it always applies.
void PassWheelGate() {
    std::this_thread::sleep_for(std::chrono::milliseconds(35));
}

struct ChatViewFixture {
    ChatViewFixture() {
        minimal::client::markdown_md4c::RegisterEngine(engine_registry, nullptr, nullptr);
        minimal::client::chat_renderers::RegisterMessageRenderers(messages, *engine_registry.get());
    }

    Theme theme{TestTheme()};
    plugins::MarkdownEngineRegistry engine_registry;
    plugins::MessageRendererRegistry messages;
    plugins::ToolResultRendererRegistry tool_renderers;
    plugins::DisplayRendererRegistry display_renderers;
};

}  // namespace

// ---------------------------------------------------------------------------
// minimal::client::chat_view::ScrollRegion (the explicit-offset node)
// ---------------------------------------------------------------------------

TEST_CASE("scroll region: offset 0 pins to the newest content") {
    auto state = std::make_shared<minimal::client::chat_view::ScrollState>();
    ftx::Elements lines;
    for (int i = 0; i < 40; ++i) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        lines.push_back(ftx::text(buf));
    }
    auto element = minimal::client::chat_view::ScrollRegion(ftx::vbox(std::move(lines)), state);

    ftx::Screen screen(80, 10);
    ftx::Render(screen, element);
    CHECK(state->applied_offset_from_bottom == 0);
    CHECK(state->content_height == 40);
    CHECK(state->viewport_height == 10);
    const auto visible = VisibleLines(screen.ToString());
    REQUIRE(visible.size() == 10);
    CHECK(*visible.begin() == 30);   // newest (bottom) content on screen
}

TEST_CASE("scroll region: the desired offset moves exactly that many lines") {
    auto state = std::make_shared<minimal::client::chat_view::ScrollState>();
    ftx::Elements lines;
    for (int i = 0; i < 40; ++i) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        lines.push_back(ftx::text(buf));
    }
    auto element = minimal::client::chat_view::ScrollRegion(ftx::vbox(std::move(lines)), state);

    state->desired_offset_from_bottom = 5;
    ftx::Screen screen(80, 10);
    ftx::Render(screen, element);
    CHECK(state->applied_offset_from_bottom == 5);
    const auto visible = VisibleLines(screen.ToString());
    REQUIRE(visible.size() == 10);
    CHECK(*visible.begin() == 25);   // 30 - 5: line-granular, no centering overshoot
}

TEST_CASE("scroll region: the offset clamps against the real content") {
    auto state = std::make_shared<minimal::client::chat_view::ScrollState>();
    ftx::Elements lines;
    for (int i = 0; i < 40; ++i) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        lines.push_back(ftx::text(buf));
    }
    auto element = minimal::client::chat_view::ScrollRegion(ftx::vbox(std::move(lines)), state);

    state->desired_offset_from_bottom = 1000;
    ftx::Screen screen(80, 10);
    ftx::Render(screen, element);
    CHECK(state->applied_offset_from_bottom == 30);   // 40 - 10: the top
    CHECK(*VisibleLines(screen.ToString()).begin() == 0);

    // A SHRUNK window (page trim) must not wedge the offset past the new top.
    state->desired_offset_from_bottom = 30;
    ftx::Elements few;
    for (int i = 0; i < 8; ++i) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        few.push_back(ftx::text(buf));
    }
    auto small = minimal::client::chat_view::ScrollRegion(ftx::vbox(std::move(few)), state);
    ftx::Screen screen2(80, 10);
    ftx::Render(screen2, small);
    CHECK(state->applied_offset_from_bottom == 0);
    CHECK(state->content_height == 10);   // stretched to the viewport, not 8
}

// The whole point of the rewrite: ONE element far taller than the viewport
// (what an unchunked multi-line thinking block renders as) scrolls line by
// line -- there is no per-element anchor to leap over.
TEST_CASE("scroll region: a single element taller than the viewport scrolls in lines") {
    auto state = std::make_shared<minimal::client::chat_view::ScrollState>();
    // One 40-line element -- paragraph() of a blank-line-free block, or a
    // plugin renderer that never opted into chunking.
    std::string body;
    for (int i = 0; i < 40; ++i) {
        if (i > 0) body += '\n';
        char buf[8];
        std::snprintf(buf, sizeof(buf), "line-%02d", i);
        body += buf;
    }
    auto element = minimal::client::chat_view::ScrollRegion(ftx::vbox(ftx::paragraph(body)), state);

    state->desired_offset_from_bottom = 1;
    ftx::Screen screen(80, 10);
    ftx::Render(screen, element);
    const auto visible = VisibleLines(screen.ToString());
    REQUIRE(visible.size() == 10);
    CHECK(*visible.begin() == 29);   // one line, not one 40-line anchor
}

// ---------------------------------------------------------------------------
// ChatView wheel scrolling
// ---------------------------------------------------------------------------

TEST_CASE("chat view: one wheel tick scrolls exactly kWheelLinesPerTick lines") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 60);

    const auto pinned = RenderElement(view.Render(snap), 80, 24);
    const int pinned_top = LowestVisibleLine(pinned);
    CHECK(pinned_top == 37);   // content line 39 (spacer) minus 23 lines above

    PassWheelGate();
    view.ScrollWheelBy(1);
    const auto after_one = RenderElement(view.Render(snap), 80, 24);
    CHECK(LowestVisibleLine(after_one) == pinned_top - 3);

    PassWheelGate();
    view.ScrollWheelBy(1);
    const auto after_two = RenderElement(view.Render(snap), 80, 24);
    CHECK(LowestVisibleLine(after_two) == pinned_top - 6);
}

TEST_CASE("chat view: the wheel gate drops ticks inside the gate window") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 60);

    (void)RenderElement(view.Render(snap), 80, 24);
    PassWheelGate();
    view.ScrollWheelBy(1);
    const auto first = RenderElement(view.Render(snap), 80, 24);

    view.ScrollWheelBy(1);   // momentum burst: dropped, no state change
    const auto second = RenderElement(view.Render(snap), 80, 24);
    CHECK(second == first);
}

TEST_CASE("chat view: scrolling clamps at both ends with no overshoot to burn") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 60);

    (void)RenderElement(view.Render(snap), 80, 24);
    view.ScrollBy(1000);   // keyboard steps: far past the top
    const auto top = RenderElement(view.Render(snap), 80, 24);
    CHECK(LowestVisibleLine(top) == 0);
    CHECK(view.IsScrolledAway());

    // The stored offset was CLAMPED at the top render, not ballooned: one
    // step back down lands on the newest content immediately.
    view.ScrollBy(-1000);
    const auto bottom = RenderElement(view.Render(snap), 80, 24);
    CHECK(LowestVisibleLine(bottom) == 37);
    CHECK_FALSE(view.IsScrolledAway());
    CHECK(VisibleLines(bottom).count(59) == 1);   // newest line on screen
}

// The old bug: alt+k/alt+j set a row cursor that silently swallowed every
// wheel tick. Now the first tick retires the cursor into a line offset (the
// wheel takes over from exactly where the cursor sat) and keeps scrolling.
TEST_CASE("chat view: a wheel tick retires the row cursor and takes over scrolling") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 60);

    const auto pinned = RenderElement(view.Render(snap), 80, 24);
    CHECK(LowestVisibleLine(pinned) == 37);   // pinned: newest content on screen

    view.MoveRowFocus(1);   // cursor on the one row (taller than the viewport)
    const auto cursor_frame = RenderElement(view.Render(snap), 80, 24);
    // Reveal pulls the row's TOP edge (its label line) to the viewport top.
    CHECK(AnyLineStartsWithCursor(cursor_frame));
    CHECK(LowestVisibleLine(cursor_frame) == 0);
    CHECK(view.IsScrolledAway());

    PassWheelGate();
    view.ScrollWheelBy(-1);   // retires the cursor, then scrolls 3 lines
    const auto after = RenderElement(view.Render(snap), 80, 24);
    CHECK_FALSE(AnyLineStartsWithCursor(after));
    CHECK(LowestVisibleLine(after) == 2);   // moved 3 lines from the reveal
    CHECK(view.IsScrolledAway());

    view.ScrollToBottom();
    const auto bottom = RenderElement(view.Render(snap), 80, 24);
    CHECK_FALSE(view.IsScrolledAway());
    CHECK(LowestVisibleLine(bottom) == 37);
}

// The cursor reveal must be judged against the VIEWPORT, not against
// absolute content coordinates: a row fully above the viewport (e.g. the
// second-newest row, where alt+k lands from a resting cursor) must pull the
// view UP to itself. Judged against the viewport HEIGHT instead, an
// above-viewport row always read "below the fold" and the reveal slammed to
// the bottom -- the exact bug the pty smoke run caught.
TEST_CASE("chat view: the row cursor reveals rows above and below the viewport") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    // Two 40-line messages: "aa-NN" (oldest) then "bb-NN" (newest).
    // scrollback_page is DESCENDING by seq (newest first), so bb goes in
    // with the higher seq but first position.
    std::vector<v1::StoredMessage> page;
    int64_t seq = 2;
    for (const auto* prefix : {"bb", "aa"}) {   // newest at index 0
        std::string text;
        for (int i = 0; i < 40; ++i) {
            if (i > 0) text += '\n';
            char buf[8];
            std::snprintf(buf, sizeof(buf), "%s-%02d", prefix, i);
            text += buf;
        }
        page.push_back(StoredUserText(seq--, text));
    }
    SessionState::Snapshot snap;
    snap.session_id = "reveal";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::move(page));

    const auto pinned = RenderElement(view.Render(snap), 80, 24);
    CHECK(VisibleLines(pinned, "bb-").count(39) == 1);   // newest content on screen

    // alt+k: cursor onto the OLDER row, fully above the viewport -> the view
    // jumps UP to its top, which carries the cursor marker.
    view.MoveRowFocus(1);
    const auto revealed = RenderElement(view.Render(snap), 80, 24);
    CHECK(AnyLineStartsWithCursor(revealed));
    const auto aa = VisibleLines(revealed, "aa-");
    CHECK(aa.count(0) == 1);   // aa-00: the older row's top on screen
    CHECK(aa.lower_bound(23) == aa.end());   // no aa-23+ visible below it

    // alt+j from there: cursor onto the NEWEST row, fully below -> the view
    // jumps DOWN so the row's head sits at the viewport's bottom edge.
    view.MoveRowFocus(-1);
    const auto back_down = RenderElement(view.Render(snap), 80, 24);
    // The row's HEAD (its label line) sits at the viewport's bottom edge.
    CHECK(AnyLineStartsWithCursor(back_down));
    CHECK(back_down.find("you") != std::string::npos);   // the head line is the label
    const auto bb = VisibleLines(back_down, "bb-");
    CHECK(bb.count(0) == 0);    // the body starts below the fold
    CHECK(bb.count(39) == 0);
}

TEST_CASE("chat view: short content never scrolls and reports pinned") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 3);

    const auto frame = RenderElement(view.Render(snap), 80, 24);
    const auto visible = VisibleLines(frame);
    CHECK(visible.size() == 3);   // nothing clipped
    view.ScrollBy(10);
    (void)RenderElement(view.Render(snap), 80, 24);
    CHECK_FALSE(view.IsScrolledAway());
}

// Regression: the scroll position was an offset from the BOTTOM only, so a
// reader parked mid-transcript slid along with every line landing below.
TEST_CASE("chat view: scrolled away, content arriving below does not move the view") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snap = SnapshotWithNumberedLines("s", 1, 60);

    (void)RenderElement(view.Render(snap), 80, 24);
    view.ScrollBy(1);
    const auto parked = RenderElement(view.Render(snap), 80, 24);
    const int parked_top = LowestVisibleLine(parked);
    REQUIRE(view.IsScrolledAway());
    // One frame with nothing new: the anchor is picked, nothing moves.
    CHECK(LowestVisibleLine(RenderElement(view.Render(snap), 80, 24)) == parked_top);
    CHECK_FALSE(view.HasUnseenBelow());

    // A new 30-line message lands below.
    auto grown = snap;
    grown.transcript_version = 2;
    std::string more;
    for (int i = 0; i < 30; ++i) more += (i ? "\n" : "") + std::string("more ") + std::to_string(i);
    auto page = *snap.scrollback_page;
    page.insert(page.begin(), StoredUserText(2, more));
    grown.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
    const auto after = RenderElement(view.Render(grown), 80, 24);
    CHECK(LowestVisibleLine(after) == parked_top);
    CHECK(view.IsScrolledAway());
    CHECK(view.HasUnseenBelow());   // the frame's "new output below" hint

    view.ScrollToBottom();
    (void)RenderElement(view.Render(grown), 80, 24);
    CHECK_FALSE(view.HasUnseenBelow());
}

// Regression: the anchor's candidates were the persisted rows only, so a
// reader parked inside the STREAMING reply (the usual place to stop and read)
// had no anchor and slid up with every streamed line.
TEST_CASE("chat view: scrolled away inside the live turn, streaming does not move the view") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto live_snapshot = [](int count) {
        auto snap = SnapshotWithNumberedLines("s", 1, 1);
        std::string text;
        for (int i = 0; i < count; ++i) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%sline-%02d", i ? "\n" : "", i + 10);
            text += buf;
        }
        LiveTurnSegment thinking;
        thinking.kind = LiveTurnSegment::Kind::Thinking;
        thinking.segment_id = 1;
        thinking.text_view = std::make_shared<const std::string>(text);
        snap.live_segments.push_back(thinking);
        return snap;
    };

    const auto snap = live_snapshot(60);
    (void)RenderElement(view.Render(snap), 80, 24);
    view.ScrollBy(1);
    const auto parked = RenderElement(view.Render(snap), 80, 24);
    const int parked_top = LowestVisibleLine(parked);
    REQUIRE(view.IsScrolledAway());
    REQUIRE(parked_top >= 10);   // the viewport's top sits inside the live block
    CHECK(LowestVisibleLine(RenderElement(view.Render(snap), 80, 24)) == parked_top);

    const auto after = RenderElement(view.Render(live_snapshot(85)), 80, 24);
    CHECK(LowestVisibleLine(after) == parked_top);
    CHECK(view.HasUnseenBelow());
}

namespace {
// Claims Thinking the way a plugin does, and says whether it was asked live.
class LiveProbeThinking final : public plugins::MessageRenderer {
public:
    ftxui::Element Render(const ChatRow& row, const Theme&,
                          const plugins::RowRenderContext& ctx) const override {
        return ftxui::text(std::string(ctx.live ? "LIVE:" : "DONE:") + row.text);
    }
};
}  // namespace

TEST_CASE("chat view: a plugin-claimed kind draws the live streaming row too") {
    ChatViewFixture fx;
    plugins::MessageRendererRegistry messages;
    messages.SetAttribution("probe-plugin");
    messages.Register(ChatRowKind::Thinking, std::make_unique<LiveProbeThinking>());
    messages.ClearAttribution();
    minimal_test::RegisterPlainChatRenderers(messages);   // core fills the rest
    minimal_test::ChatViewHarness view(fx.theme, messages, fx.tool_renderers, fx.display_renderers);

    auto snap = SnapshotWithNumberedLines("s", 1, 1);
    LiveTurnSegment thinking;
    thinking.kind = LiveTurnSegment::Kind::Thinking;
    thinking.segment_id = 1;
    thinking.text_view = std::make_shared<const std::string>("pondering");
    snap.live_segments.push_back(thinking);
    const auto frame = RenderElement(view.Render(snap), 80, 24);
    CHECK(frame.find("LIVE:pondering") != std::string::npos);
}

namespace {
class ThrowingUserText final : public plugins::MessageRenderer {
public:
    ftxui::Element Render(const ChatRow&, const Theme&,
                          const plugins::RowRenderContext&) const override {
        throw std::runtime_error("renderer bug");
    }
};
}  // namespace

// The settled row's render is cached under its key: a throw that left it
// empty would erase the message for the rest of the session.
TEST_CASE("chat view: a throwing message renderer degrades to the plain row, twice") {
    ChatViewFixture fx;
    plugins::MessageRendererRegistry messages;
    messages.SetAttribution("probe-plugin");
    messages.Register(ChatRowKind::UserText, std::make_unique<ThrowingUserText>());
    messages.ClearAttribution();
    minimal_test::RegisterPlainChatRenderers(messages);
    minimal_test::ChatViewHarness view(fx.theme, messages, fx.tool_renderers, fx.display_renderers);

    const auto snap = SnapshotWithNumberedLines("s", 1, 1);
    CHECK(RenderElement(view.Render(snap), 80, 24).find("line-00") != std::string::npos);
    // The second frame is served from the row cache.
    CHECK(RenderElement(view.Render(snap), 80, 24).find("line-00") != std::string::npos);
}

TEST_CASE("chat view: a throwing message renderer leaves a just-sent message in view",
          "[regression]") {
    ChatViewFixture fx;
    plugins::MessageRendererRegistry messages;
    messages.Register(ChatRowKind::UserText, std::make_unique<ThrowingUserText>());
    minimal_test::RegisterPlainChatRenderers(messages);
    minimal_test::ChatViewHarness view(fx.theme, messages, fx.tool_renderers, fx.display_renderers);
    auto snap = SnapshotWithNumberedLines("s", 1, 1);
    snap.pending_user_messages.push_back({.turn_id = 3, .text = "queued words"});
    CHECK(RenderElement(view.Render(snap), 80, 24).find("queued words") != std::string::npos);
}

TEST_CASE("chat view: a live reply with no markdown stream shows its raw text") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    auto snap = SnapshotWithNumberedLines("s", 1, 1);
    LiveTurnSegment reply;
    reply.kind = LiveTurnSegment::Kind::Text;
    reply.segment_id = 1;
    reply.text_view = std::make_shared<const std::string>("raw reply text");
    snap.live_segments.push_back(reply);
    // No LiveTextStreamSlot: the engine could not make a stream for it.
    CHECK(RenderElement(view.Render(snap), 80, 24).find("raw reply text") != std::string::npos);
}

TEST_CASE("chat view: a live tool call core cannot resolve still shows its place") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    auto snap = SnapshotWithNumberedLines("s", 1, 1);
    LiveTurnSegment call;
    call.kind = LiveTurnSegment::Kind::Tool;
    call.segment_id = 1;
    call.tool_use_id = "t-unknown";   // in neither snapshot.tools nor final_tool
    snap.live_segments.push_back(call);
    CHECK(RenderElement(view.Render(snap), 80, 24).find("tool call") != std::string::npos);
}

TEST_CASE("chat view: rows that leave the transcript release their box slots, windowed too") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snapshot_of = [](uint64_t version, int first_seq, int last_seq) {
        SessionState::Snapshot snap;
        snap.session_id = "s";
        snap.transcript_version = version;
        std::vector<v1::StoredMessage> page;   // newest first
        for (int seq = last_seq; seq >= first_seq; --seq) {
            page.push_back(StoredUserText(seq, "row " + std::to_string(seq)));
        }
        snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
        return snap;
    };
    const auto full = snapshot_of(1, 1, 40);
    // A few frames: the first assembles everything and measures it; later
    // ones run windowed.
    for (int i = 0; i < 3; ++i) (void)RenderElement(view.Render(full), 80, 24);
    const std::size_t before = view.row_box_slot_count_for_test();
    REQUIRE(before >= 40);

    // The oldest ten rows leave (a window trim); every survivor is measured,
    // so this frame is windowed.
    (void)RenderElement(view.Render(snapshot_of(2, 11, 40)), 80, 24);
    CHECK(view.row_box_slot_count_for_test() == before - 10);
}

TEST_CASE("chat view: a session switch carries none of the old session's row geometry",
          "[chat_view][windowing]") {
    // Both sessions' rows start at seq 1: the old session's boxes followed the
    // colliding keys onto the new rows as measured spans, so the first frame
    // windowed the new rows by the old rows' heights.
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto session = [](const std::string& id, const std::string& prefix, int lines) {
        SessionState::Snapshot snap;
        snap.session_id = id;
        snap.transcript_version = 1;
        std::vector<v1::StoredMessage> page;   // newest first
        for (int seq = 30; seq >= 1; --seq) {
            char tag[16];
            std::snprintf(tag, sizeof(tag), "%s-%02d", prefix.c_str(), seq - 1);
            std::string text;
            for (int l = 0; l < lines; ++l) text += (l > 0 ? "\n" : "") + std::string(tag);
            page.push_back(StoredUserText(seq, text));
        }
        snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
        return snap;
    };
    // One full-assembly frame of tall rows: every row's geometry is measured.
    (void)RenderElement(view.Render(session("a", "a", 10)), 80, 24);
    const auto frame = RenderElement(view.Render(session("b", "b", 1)), 80, 24);
    const auto seen = VisibleLines(frame, "b-");
    CHECK(seen.count(29) == 1);
    CHECK(seen.count(24) == 1);   // a screenful of short rows, not three under a filler
}

TEST_CASE("chat view: a row cursor whose row leaves the page is dropped",
          "[chat_view][row_cursor]") {
    // The cursor kept naming the trimmed row: copy found nothing, where with no
    // cursor it copies the newest reply.
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto snapshot_of = [](uint64_t version, int first_seq) {
        SessionState::Snapshot snap;
        snap.session_id = "s";
        snap.transcript_version = version;
        std::vector<v1::StoredMessage> page;   // newest first
        v1::StoredMessage reply;
        reply.set_seq(40);
        reply.mutable_message()->set_role(v1::ROLE_ASSISTANT);
        reply.mutable_message()->add_content()->mutable_text()->set_text("the reply");
        page.push_back(reply);
        for (int seq = 39; seq >= first_seq; --seq) {
            page.push_back(StoredUserText(seq, "row " + std::to_string(seq)));
        }
        snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
        return snap;
    };
    (void)RenderElement(view.Render(snapshot_of(1, 1)), 80, 24);
    view.MoveRowFocus(100);   // the oldest row, seq 1
    (void)RenderElement(view.Render(snapshot_of(1, 1)), 80, 24);
    REQUIRE(view.FocusedCopySource().has_value());
    CHECK(view.FocusedCopySource()->text == "row 1");

    (void)RenderElement(view.Render(snapshot_of(2, 11)), 80, 24);   // seq 1-10 trimmed
    const auto copied = view.FocusedCopySource();
    REQUIRE(copied.has_value());
    CHECK(copied->text == "the reply");
}

TEST_CASE("chat view: a zero scroll step keeps the row cursor", "[chat_view][row_cursor]") {
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "s";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{StoredUserText(2, "newer"), StoredUserText(1, "older")});
    (void)RenderElement(view.Render(snap), 80, 24);
    view.MoveRowFocus(1);
    view.ScrollBy(0);
    view.ScrollWheelBy(0);
    const auto copied = view.FocusedCopySource();
    REQUIRE(copied.has_value());
    CHECK(copied->text == "older");
}

TEST_CASE("chat view: every task a launcher sent is labelled by it, without the budget line") {
    // A child's chat labelled the task its parent gave it "you", the
    // harness's budget line included -- and once the first was, a continued
    // task still read "you": nothing said who sent a later message. The row
    // says now (StoredMessage.sent_by_session_id).
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    const auto sent = [](int64_t seq, const std::string& text, const std::string& by) {
        auto stored = StoredUserText(seq, text);
        stored.set_sent_by_session_id(by);
        return stored;
    };
    SessionState::Snapshot snap;
    snap.session_id = "child";
    snap.transcript_version = 1;
    // Descending, as a page arrives.
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{
            sent(3, "now fix it\n\n(Budget: 5 rounds. The last one is for your answer.)",
                 "root"),
            sent(2, "keep (Budget: as agreed)", "root"),
            sent(1, "map the parser\n\n(Budget: 20 rounds. The last one is for your "
                    "answer, given as your reply.)",
                 "root"),
            StoredUserText(0, "typed here")});
    auto frame = minimal::client::ChatFrameFrom(snap);
    frame.breadcrumb = {{"root", "auth-refactor"}, {"child", "explore: map the parser"}};

    const auto shown = RenderElement(view.Render(frame, {}), 80, 20);
    INFO(shown);
    std::size_t labels = 0;   // three sent rows
    for (std::size_t at = shown.find("task from auth-refactor"); at != std::string::npos;
         at = shown.find("task from auth-refactor", at + 1)) {
        ++labels;
    }
    CHECK(labels == 3);
    CHECK(shown.find("map the parser") != std::string::npos);
    CHECK(shown.find("now fix it") != std::string::npos);
    CHECK(shown.find("you") != std::string::npos);   // the typed one is the person's
    // A task whose own words merely look like a budget line keeps them.
    CHECK(shown.find("keep (Budget: as agreed)") != std::string::npos);
    CHECK(shown.find("(Budget: 5 rounds") == std::string::npos);
    CHECK(shown.find("(Budget: 20 rounds") == std::string::npos);

    // A sender the breadcrumb does not name reads as its short id.
    frame.breadcrumb.clear();
    const auto unnamed = RenderElement(view.Render(frame, {}), 80, 20);
    INFO(unnamed);
    CHECK(unnamed.find("task from root") != std::string::npos);
    CHECK(unnamed.find("(Budget: 5 rounds") == std::string::npos);
}

TEST_CASE("chat view: a delivered signal is a labelled notice, its sender named",
          "[chat_view][signal]") {
    // A schedule's prompt and another session's message drew as the
    // person's own "you" row, the raw <signal ...> frame and its escaped
    // body on show.
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "s";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{
            StoredUserText(3, "<signal source=\"sessions\" from=\"01MB745FT3G5Z2JX\">\n"
                              "from a stranger\n</signal>"),
            StoredUserText(2, "<signal source=\"sessions\" from=\"PEER01SESSION\">\n"
                              "reply ok &amp; nothing else\n</signal>"),
            StoredUserText(1, "<signal source=\"scheduler\" signal=\"prompt\" "
                              "schedule=\"sch-1\">\nsay the time is up\n</signal>")});
    auto frame = minimal::client::ChatFrameFrom(snap);
    // A name of control characters alone is none.
    frame.session_names = {{"PEER01SESSION", "release-notes"}, {"01MB745FT3G5Z2JX", "\x1b\x07"}};

    const auto shown = RenderElement(view.Render(frame, {}), 100, 20);
    INFO(shown);
    CHECK(shown.find("↯ scheduler · prompt") != std::string::npos);
    CHECK(shown.find("schedule sch-1") != std::string::npos);
    CHECK(shown.find("say the time is up") != std::string::npos);
    // A named session goes by its name; one the client cannot name, by the
    // start of its id.
    CHECK(shown.find("from release-notes") != std::string::npos);
    CHECK(shown.find("from 01MB745F") != std::string::npos);
    CHECK(shown.find("01MB745FT") == std::string::npos);
    CHECK(shown.find("reply ok & nothing else") != std::string::npos);
    CHECK(shown.find("<signal") == std::string::npos);
    CHECK(shown.find("you") == std::string::npos);

    // Copied, a signal is its body.
    view.MoveRowFocus(-1);
    const auto copied = view.FocusedCopySource();
    REQUIRE(copied.has_value());
    CHECK(copied->text == "from a stranger");
    CHECK(copied->what == "signal");
}

TEST_CASE("the chat frame names every named session open in a tab", "[chat_view][signal]") {
    AppState::TabSnapshot plain;
    plain.session_id = "A";
    plain.display_name = "auth-refactor";
    plain.unit_id = "A";
    plain.unit_title = "auth-refactor";
    AppState::TabSnapshot unit;   // shows a member; the root and another are known
    unit.session_id = "B2";
    unit.display_name = "explore: parser";
    unit.unit_id = "B";
    unit.unit_title = "release-notes";
    const auto member = [](const std::string& id, const std::string& title) {
        MemberRow row;
        row.session_id = id;
        row.title = title;
        return row;
    };
    unit.members = {member("B", "release-notes"), member("B2", "explore: parser"),
                    member("B3", "")};
    AppState::TabSnapshot sessionless;   // no session yet: nothing to name
    const auto names = SessionNamesOf({plain, unit, sessionless});
    CHECK(names == std::map<std::string, std::string>{{"A", "auth-refactor"},
                                                      {"B", "release-notes"},
                                                      {"B2", "explore: parser"}});
}

TEST_CASE("chat view: with no signal renderer, the row still says where it came from",
          "[chat_view][signal]") {
    // The last resort drew a row's text: a signal's is its body alone,
    // anonymous prose without its source, signal or details.
    Theme theme{TestTheme()};
    plugins::MessageRendererRegistry none;
    plugins::ToolResultRendererRegistry tool_renderers;
    plugins::DisplayRendererRegistry display_renderers;
    minimal_test::ChatViewHarness view(theme, none, tool_renderers, display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "s";
    snap.transcript_version = 1;
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(
        std::vector<v1::StoredMessage>{
            StoredUserText(2, "<signal source=\"scheduler\" signal=\"cancelled\" "
                              "schedule=\"sch-2\"></signal>"),
            StoredUserText(1, "<signal source=\"scheduler\" signal=\"prompt\" "
                              "schedule=\"sch-1\">\nrun the tests\n</signal>")});
    const auto shown = RenderElement(view.Render(snap), 100, 10);
    INFO(shown);
    CHECK(shown.find("↯ scheduler · prompt · schedule sch-1") != std::string::npos);
    CHECK(shown.find("run the tests") != std::string::npos);
    CHECK(shown.find("↯ scheduler · cancelled · schedule sch-2") != std::string::npos);
}

TEST_CASE("chat view: a resize or a stamp toggle re-measures every row before windowing again",
          "[chat_view][windowing][regression]") {
    // Review: only a collapse toggle re-measured; rows outside the window
    // kept the spans of the old width, which the filler math trusted.
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "s";
    snap.transcript_version = 1;
    std::vector<v1::StoredMessage> page;   // newest first
    for (int seq = 40; seq >= 1; --seq) page.push_back(StoredUserText(seq, "row " + std::to_string(seq)));
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
    for (int i = 0; i < 3; ++i) (void)RenderElement(view.Render(snap), 80, 24);
    REQUIRE_FALSE(view.last_assembly_full_for_test());   // windowed by now

    (void)RenderElement(view.Render(snap), 50, 24);   // laid out at the new width
    (void)RenderElement(view.Render(snap), 50, 24);   // the width seen: every row again
    CHECK(view.last_assembly_full_for_test());
    (void)RenderElement(view.Render(snap), 50, 24);
    CHECK_FALSE(view.last_assembly_full_for_test());

    view.ToggleTimestamps();
    (void)RenderElement(view.Render(snap), 50, 24);
    CHECK(view.last_assembly_full_for_test());
}

TEST_CASE("chat view: a row cursor onto a row the last window left out reveals it",
          "[chat_view][windowing][row_cursor][regression]") {
    // Review: the reveal read the row's box, which a windowed layout had not
    // refreshed since another scroll offset -- not its measured span.
    ChatViewFixture fx;
    minimal_test::ChatViewHarness view(fx.theme, fx.messages, fx.tool_renderers, fx.display_renderers);
    SessionState::Snapshot snap;
    snap.session_id = "s";
    snap.transcript_version = 1;
    std::vector<v1::StoredMessage> page;   // newest first
    for (int seq = 60; seq >= 1; --seq) {
        page.push_back(StoredUserText(seq, "row-" + std::to_string(seq)));
    }
    snap.scrollback_page = std::make_shared<const std::vector<v1::StoredMessage>>(page);
    for (int i = 0; i < 3; ++i) (void)RenderElement(view.Render(snap), 80, 24);
    view.ScrollBy(1000);   // to the oldest rows, windowed there
    for (int i = 0; i < 3; ++i) (void)RenderElement(view.Render(snap), 80, 24);
    REQUIRE(RenderElement(view.Render(snap), 80, 24).find("row-60") == std::string::npos);
    REQUIRE_FALSE(view.last_assembly_full_for_test());
    view.MoveRowFocus(-1);   // nothing focused: the newest row, far below
    // The first frame with the cursor already shows it: its head on the last
    // line, the row before it just above.
    const std::string frame = RenderElement(view.Render(snap), 80, 24);
    INFO(frame);
    CHECK(frame.find("row-59") != std::string::npos);
}
