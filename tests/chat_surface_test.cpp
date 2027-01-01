// The bundled chat-view plugin's surface: config, the fold preference shared
// by every pane and kept in the plugin's state, actions and the mouse routed
// to the view, and a pane drawing a ChatFrame.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "chat_renderers_fixture.hpp"
#include "chat_surface.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"

#include "minimal/client/plugins/core_registrations.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/v1/session_service.pb.h"

namespace plugins = minimal::client::plugins;
namespace chat_view = minimal::client::chat_view;
using minimal::client::ColorDepth;
using minimal::client::Theme;
using minimal::testing::RenderElement;

namespace {

const Theme& TestTheme() {
    static const Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    return theme;
}

// Keeps what SaveState stored, like the host's per-plugin file.
class StateUi final : public plugins::HostUi {
public:
    nlohmann::json state;
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    nlohmann::json LoadState() const override { return state; }
    bool SaveState(const nlohmann::json& saved) override {
        state = saved;
        return saves_work;
    }
    bool saves_work = true;
};

class FakeChatHost final : public plugins::ChatHost {
public:
    FakeChatHost() {
        plugins::RegisterPlainMarkdownEngine(engines);
        minimal_test::RegisterPlainChatRenderers(messages);
    }
    const plugins::MessageRendererRegistry& MessageRenderers() const override { return messages; }
    const plugins::ToolResultRendererRegistry& ToolRenderers() const override { return tools; }
    const plugins::DisplayRendererRegistry& DisplayRenderers() const override { return displays; }
    const plugins::MarkdownEngine& Markdown() const override { return *engines.get(); }
    std::string KeyFor(std::string_view action) const override { return std::string(action); }
    void CancelQueued(const std::string& tab_id, std::uint64_t turn_id) override {
        cancelled.emplace_back(tab_id, turn_id);
    }
    void Notice(const std::string&, const std::string& text) override { notices.push_back(text); }
    void RequestRedraw() override {}
    // The surface's copy, recorded: no test reaches the real clipboard.
    chat_view::Surface::CopyFn Copier() {
        return [this](const std::string& text) {
            copied.push_back(text);
            return chat_view::ClipboardResult{chat_view::ClipboardResult::Route::kCommand,
                                              "pbcopy"};
        };
    }

    plugins::MarkdownEngineRegistry engines;
    plugins::MessageRendererRegistry messages;
    plugins::ToolResultRendererRegistry tools;
    plugins::DisplayRendererRegistry displays;
    std::vector<std::pair<std::string, std::uint64_t>> cancelled;
    std::vector<std::string> notices;
    std::vector<std::string> copied;
};

minimal::v1::StoredMessage UserText(std::int64_t seq, const std::string& text) {
    minimal::v1::StoredMessage stored;
    stored.set_seq(seq);
    stored.mutable_message()->set_role(minimal::v1::ROLE_USER);
    stored.mutable_message()->add_content()->mutable_text()->set_text(text);
    return stored;
}

minimal::v1::StoredMessage AssistantText(std::int64_t seq, const std::string& text) {
    minimal::v1::StoredMessage stored = UserText(seq, text);
    stored.mutable_message()->set_role(minimal::v1::ROLE_ASSISTANT);
    return stored;
}

// `messages` oldest first, as read; the frame's page is newest first.
plugins::ChatFrame FrameOf(std::vector<minimal::v1::StoredMessage> messages) {
    std::reverse(messages.begin(), messages.end());
    plugins::ChatFrame frame;
    frame.session_id = "s";
    frame.transcript_version = 1;
    frame.scrollback_page =
        std::make_shared<const std::vector<minimal::v1::StoredMessage>>(std::move(messages));
    return frame;
}

class OneTabFocus final : public plugins::FocusProvider {
public:
    std::string FocusedSessionId() const override { return "s"; }
    std::vector<plugins::TabInfo> Tabs() const override {
        return {{.tab_id = "tab-a", .view_id = "tab-a"}};   // the pane is named by its view id
    }
};

}  // namespace

TEST_CASE("chat surface: the fold config is auto, expanded or collapsed", "[chat_surface]") {
    CHECK(chat_view::ParseSurfaceConfig(nlohmann::json::object()).fold_thinking ==
          chat_view::kFoldDefaultAuto);
    const auto config = chat_view::ParseSurfaceConfig(
        {{"fold_thinking", "collapsed"}, {"fold_tools", "expanded"}});
    CHECK(config.fold_thinking == chat_view::kFoldCollapsed);
    CHECK(config.fold_tools == chat_view::kFoldExpanded);
    CHECK_THROWS(chat_view::ParseSurfaceConfig({{"fold_tools", "sideways"}}));
    CHECK_THROWS(chat_view::ParseSurfaceConfig({{"unknown", 1}}));
}

TEST_CASE("chat surface: declares the chat keys", "[chat_surface]") {
    chat_view::Surface surface({}, nullptr);
    std::vector<std::string> ids;
    for (const auto& action : surface.Actions()) ids.push_back(action.id);
    CHECK(std::find(ids.begin(), ids.end(), "chat.scroll_bottom") != ids.end());
    CHECK(std::find(ids.begin(), ids.end(), "chat.toggle_thinking_fold") != ids.end());
    CHECK(std::find(ids.begin(), ids.end(), "chat.load_older") == ids.end());   // core's
}

TEST_CASE("chat surface: a fold toggle flips every pane and is kept", "[chat_surface]") {
    StateUi ui;
    FakeChatHost host;
    {
        chat_view::Surface surface({}, &ui, nullptr, host.Copier());
        auto a = surface.Make(host, "tab-a", TestTheme());
        auto b = surface.Make(host, "tab-b", TestTheme());
        a->OnAction("chat.toggle_thinking_fold");
        REQUIRE(host.notices.size() == 1);
        CHECK(host.notices[0].find("thinking rows: ") == 0);
        CHECK(host.notices[0].find("(saved)") != std::string::npos);
        CHECK(surface.fold_thinking() != chat_view::kFoldDefaultAuto);
    }
    // The next launch starts from the saved choice, over the config.
    const std::string saved = ui.state.value("fold_thinking", "");
    CHECK((saved == "collapsed" || saved == "expanded"));
    chat_view::Surface next({}, &ui, nullptr, host.Copier());
    CHECK(next.fold_thinking() ==
          (saved == "collapsed" ? chat_view::kFoldCollapsed : chat_view::kFoldExpanded));
}

TEST_CASE("chat surface: a saved fold of the wrong type is ignored", "[chat_surface]") {
    StateUi ui;
    ui.state = {{"fold_thinking", 1}, {"fold_thinking.configured", 2}, {"fold_tools", nullptr}};
    chat_view::Surface surface({}, &ui);
    CHECK(surface.fold_thinking() == chat_view::kFoldDefaultAuto);
    CHECK(surface.fold_tools() == chat_view::kFoldDefaultAuto);
}

TEST_CASE("chat surface: a fold toggle that could not be saved says so", "[chat_surface]") {
    // Regression: the notice read "(saved)" whenever a host existed, so an
    // unwritable data dir lost the preference while claiming to keep it.
    StateUi ui;
    ui.saves_work = false;
    FakeChatHost host;
    chat_view::Surface surface({}, &ui, nullptr, host.Copier());
    auto a = surface.Make(host, "tab-a", TestTheme());
    a->OnAction("chat.toggle_tool_fold");
    REQUIRE(host.notices.size() == 1);
    CHECK(host.notices[0].find("(saved)") == std::string::npos);
    CHECK(host.notices[0].find("NOT saved") != std::string::npos);
}

TEST_CASE("chat pane: draws a frame; the mouse outside the chat falls through",
          "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    plugins::ChatFrame frame;
    frame.session_id = "s";
    frame.transcript_version = 1;
    frame.scrollback_page = std::make_shared<const std::vector<minimal::v1::StoredMessage>>(
        std::vector<minimal::v1::StoredMessage>{UserText(1, "hello pane")});
    const auto drawn = RenderElement(pane->Render(frame), 80, 10);
    CHECK(drawn.find("hello pane") != std::string::npos);

    ftxui::Mouse wheel;
    wheel.button = ftxui::Mouse::WheelUp;
    wheel.motion = ftxui::Mouse::Pressed;
    wheel.y = 500;   // far below the chat's viewport
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", wheel)));
    pane->OnSubmitted();   // no crash, nothing to assert beyond following the newest
}

TEST_CASE("chat pane: chat.copy copies a row's source, the newest reply without a cursor",
          "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());

    // Nothing drawn yet: nothing to copy, and nothing reaches the clipboard.
    pane->OnAction("chat.copy");
    CHECK(host.copied.empty());
    REQUIRE(host.notices.size() == 1);
    CHECK(host.notices[0] == "nothing to copy here");

    const std::string reply = "# Plan\n\n- one long line that the pane would wrap at 40 columns\n";
    RenderElement(pane->Render(FrameOf({UserText(1, "do it"), AssistantText(2, reply)})), 40, 20);
    pane->OnAction("chat.copy");
    // The markdown as written: no wrapping, gutter or heading styling.
    REQUIRE(host.copied.size() == 1);
    CHECK(host.copied[0] == reply);
    CHECK(host.notices.back() == "copied the reply (3 lines)");

    // The row cursor picks the row: up from the newest reaches the prompt.
    pane->OnAction("chat.row_up");
    pane->OnAction("chat.copy");
    REQUIRE(host.copied.size() == 2);
    CHECK(host.copied[1] == "do it");
    CHECK(host.notices.back() == "copied the message (1 line)");
}

TEST_CASE("chat pane: the turn in flight's text is the newest reply", "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    plugins::ChatFrame frame = FrameOf({UserText(1, "go"), AssistantText(2, "settled")});
    plugins::ChatLiveSegment live;
    live.segment_id = 7;
    live.text = std::make_shared<const std::string>("streaming now");
    frame.live_segments.push_back(live);
    RenderElement(pane->Render(frame), 60, 20);

    auto* chat = dynamic_cast<chat_view::Pane*>(pane.get());
    REQUIRE(chat != nullptr);
    CHECK(chat->view().ReplyCopySource(1)->text == "streaming now");
    CHECK(chat->view().ReplyCopySource(2)->text == "settled");
    CHECK_FALSE(chat->view().ReplyCopySource(3).has_value());
}

TEST_CASE("chat-view /copy: the focused tab's newest or N-th reply", "[chat_surface]") {
    FakeChatHost host;
    OneTabFocus focus;
    auto link = std::make_shared<chat_view::SurfaceLink>();
    chat_view::CopyCommand command(link, &focus);
    // The surface is not there yet (its hook runs after the command's).
    CHECK(command.Run({}, ""));
    {
        chat_view::Surface surface({}, nullptr, link, host.Copier());
        auto pane = surface.Make(host, "tab-a", TestTheme());
        RenderElement(pane->Render(FrameOf({AssistantText(1, "older"), UserText(2, "again"),
                                            AssistantText(3, "newer")})),
                      60, 20);
        CHECK(command.Run({}, ""));
        CHECK(command.Run({"2"}, "2"));
        CHECK(command.Run({"3"}, "3"));
        CHECK(command.Run({"x"}, "x"));
        REQUIRE(host.copied == std::vector<std::string>{"newer", "older"});
        CHECK(host.notices[2] == "there are fewer than 3 replies loaded");
        CHECK(host.notices[3].find("usage: /copy") == 0);
    }
    // The surface went away: the command finds no pane, and says nothing.
    CHECK(link->surface == nullptr);
    CHECK(command.Run({}, ""));
    CHECK(host.copied.size() == 2);
}

TEST_CASE("chat pane: chat.copy_code on a new reply with the same text starts at its first block",
          "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    const std::string two_blocks = "```\na\n```\n```\nb\n```";
    RenderElement(pane->Render(FrameOf({UserText(1, "go"), AssistantText(2, two_blocks)})), 60, 20);
    pane->OnAction("chat.copy_code");
    plugins::ChatFrame again =
        FrameOf({UserText(1, "go"), AssistantText(2, two_blocks), UserText(3, "again"),
                 AssistantText(4, two_blocks)});
    again.transcript_version = 2;
    RenderElement(pane->Render(again), 60, 20);
    pane->OnAction("chat.copy_code");
    // Keyed on the text alone, the new reply went on at the old one's next.
    CHECK(host.copied == std::vector<std::string>{"a", "a"});
}

TEST_CASE("chat pane: chat.copy_code copies the reply's code blocks in turn", "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());

    pane->OnAction("chat.copy_code");
    CHECK(host.notices.back() == "nothing to copy code from here");

    RenderElement(pane->Render(FrameOf({UserText(1, "go"), AssistantText(2, "no code at all")})),
                  60, 20);
    pane->OnAction("chat.copy_code");
    CHECK(host.notices.back() == "no code block in the reply");

    plugins::ChatFrame with_code = FrameOf({UserText(1, "go"), AssistantText(2, "no code at all"),
                                            AssistantText(3, "```bash\nls\n```\n```\nb\n```")});
    with_code.transcript_version = 2;   // the transcript moved
    RenderElement(pane->Render(with_code), 60, 20);
    pane->OnAction("chat.copy_code");
    pane->OnAction("chat.copy_code");
    pane->OnAction("chat.copy_code");   // wraps around
    REQUIRE(host.copied == std::vector<std::string>{"ls", "b", "ls"});
    CHECK(host.notices[2] ==
          "copied the code block 1 of 2, bash (1 line) -- chat.copy_code again: the next");
    CHECK(host.notices[3] == "copied the code block 2 of 2 (1 line) -- chat.copy_code again: the next");

    OneTabFocus focus;
    auto link = std::make_shared<chat_view::SurfaceLink>();
    // The command reaches this surface's pane through a link of its own.
    chat_view::Surface linked({}, nullptr, link, host.Copier());
    auto linked_pane = linked.Make(host, "tab-a", TestTheme());
    RenderElement(linked_pane->Render(FrameOf({AssistantText(1, "```\nx\n```\n```\ny\n```")})),
                  60, 20);
    chat_view::CopyCommand command(link, &focus);
    CHECK(command.Run({"code", "2"}, "code 2"));
    CHECK(host.copied.back() == "y");
    CHECK(command.Run({"code", "3"}, "code 3"));
    CHECK(host.notices.back() == "the reply has 2 code blocks");
    CHECK(command.Run({"code", "1", "2"}, "code 1 2"));
    CHECK(host.notices.back().find("usage: /copy") == 0);
}

TEST_CASE("chat pane: a double-click copies the row under it", "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    const std::string drawn = RenderElement(
        pane->Render(FrameOf({UserText(1, "first prompt"), AssistantText(2, "the answer")})), 60, 20);

    // The screen row the reply's text sits on.
    int answer_y = -1;
    int y = 0;
    for (std::size_t start = 0; start < drawn.size(); ++y) {
        const std::size_t end = drawn.find('\n', start);
        const std::string line = drawn.substr(start, end == std::string::npos ? end : end - start);
        if (line.find("the answer") != std::string::npos) answer_y = y;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    REQUIRE(answer_y >= 0);

    ftxui::Mouse click;
    click.button = ftxui::Mouse::Left;
    click.motion = ftxui::Mouse::Pressed;
    click.y = answer_y;
    // One click falls through (text selection); the second copies.
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", click)));
    CHECK(pane->OnMouse(ftxui::Event::Mouse("", click)));
    REQUIRE(host.copied == std::vector<std::string>{"the answer"});
    // A third starts a new pair rather than copying again.
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", click)));
    CHECK(host.copied.size() == 1);
    // A wheel tick between two clicks moved the rows: the next is a first.
    ftxui::Mouse wheel = click;
    wheel.button = ftxui::Mouse::WheelUp;
    CHECK(pane->OnMouse(ftxui::Event::Mouse("", wheel)));
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", click)));
    CHECK(host.copied.size() == 1);
}

TEST_CASE("chat pane: chat.copy_code cycles a reply still streaming", "[chat_surface][regression]") {
    // Review: the cycle was keyed on the text too, which every delta changes.
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    plugins::ChatFrame frame = FrameOf({UserText(1, "go")});
    plugins::ChatLiveSegment live;
    live.segment_id = 7;
    live.text = std::make_shared<const std::string>("```\na\n```\n```\nb\n```\n");
    frame.live_segments.push_back(live);
    frame.turn_busy = true;
    RenderElement(pane->Render(frame), 60, 20);
    pane->OnAction("chat.copy_code");
    frame.live_segments[0].text =
        std::make_shared<const std::string>("```\na\n```\n```\nb\n```\nand more");
    RenderElement(pane->Render(frame), 60, 20);
    pane->OnAction("chat.copy_code");
    CHECK(host.copied == std::vector<std::string>{"a", "b"});
}

TEST_CASE("chat pane: a live reply capped mid-stream shows the cap's marker whole",
          "[chat_surface][regression]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto made = surface.Make(host, "tab-a", TestTheme());
    plugins::ChatFrame frame = FrameOf({UserText(1, "go")});
    plugins::ChatLiveSegment live;
    live.segment_id = 7;
    live.text = std::make_shared<const std::string>("abcdef");
    frame.live_segments.push_back(live);
    frame.turn_busy = true;
    RenderElement(made->Render(frame), 60, 20);
    // The cap cut before what the stream had already seen, then its marker.
    frame.live_segments[0].text = std::make_shared<const std::string>("abcd[CUT-MARK]");
    frame.live_segments[0].text_truncated = true;
    const auto drawn = RenderElement(made->Render(frame), 60, 20);
    CHECK(drawn.find("abcd[CUT-MARK]") != std::string::npos);
}

TEST_CASE("chat pane: a click beside the chat's columns is not the chat's", "[chat_surface]") {
    // The hit-tests went by the screen row alone: a click a side view declined,
    // on the same rows, copied or toggled the chat row there.
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto pane = surface.Make(host, "tab-a", TestTheme());
    const std::string drawn = RenderElement(
        pane->Render(FrameOf({UserText(1, "first prompt"), AssistantText(2, "the answer")})), 60, 20);
    int answer_y = -1;
    int y = 0;
    for (std::size_t start = 0; start < drawn.size(); ++y) {
        const std::size_t end = drawn.find('\n', start);
        const std::string line = drawn.substr(start, end == std::string::npos ? end : end - start);
        if (line.find("the answer") != std::string::npos) answer_y = y;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    REQUIRE(answer_y >= 0);

    ftxui::Mouse click;
    click.button = ftxui::Mouse::Left;
    click.motion = ftxui::Mouse::Pressed;
    click.x = 70;   // right of the 60-column chat
    click.y = answer_y;
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", click)));
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", click)));
    CHECK(host.copied.empty());

    ftxui::Mouse wheel = click;
    wheel.button = ftxui::Mouse::WheelUp;
    CHECK_FALSE(pane->OnMouse(ftxui::Event::Mouse("", wheel)));
}

TEST_CASE("chat surface: the breadcrumb names the shown member's place, root first",
          "[chat_surface][unit]") {
    const plugins::MemberPath path = {
        {"s-root", "auth-refactor"}, {"s-a", "explore-api"}, {"s-unnamedmember", ""}};
    const auto frame = RenderElement(chat_view::BreadcrumbRow(path, TestTheme()), 80, 1);
    INFO(frame);
    CHECK(frame.find("auth-refactor › explore-api › ") != std::string::npos);
    CHECK(frame.find("s-unname") != std::string::npos);   // its id stands in for a name
    CHECK(frame.find("s-unnamedm") == std::string::npos);

    // Narrow, and deep: the way there gives way, the shown member stays.
    const plugins::MemberPath deep = {{"s-root", std::string(30, 'r')},
                                      {"s-a", std::string(30, 'a')},
                                      {"s-b", std::string(30, 'b')},
                                      {"s-shown", "grep-callers"}};
    const auto narrow = RenderElement(chat_view::BreadcrumbRow(deep, TestTheme()), 40, 1);
    INFO(narrow);
    CHECK(narrow.find("grep-callers") != std::string::npos);
    CHECK(narrow.find("rrrr") != std::string::npos);   // the root's start, cut after
}

TEST_CASE("chat surface: a pane out of focus lets its drawn rows go, and draws the same on return",
          "[chat_surface]") {
    FakeChatHost host;
    auto link = std::make_shared<chat_view::SurfaceLink>();
    chat_view::Surface surface({}, nullptr, link, host.Copier());
    auto a_made = surface.Make(host, "tab-a", TestTheme());
    auto b_made = surface.Make(host, "tab-b", TestTheme());
    auto& a = static_cast<chat_view::Pane&>(*a_made);
    auto& b = static_cast<chat_view::Pane&>(*b_made);

    // Far more rows than the viewport, a thinking row among them to fold.
    std::vector<minimal::v1::StoredMessage> messages;
    for (int i = 1; i <= 40; ++i) {
        const std::string number = std::to_string(i);
        messages.push_back(i % 2 == 1 ? UserText(i, number) : AssistantText(i, number));
    }
    messages[9].mutable_message()->add_content()->mutable_thinking()->set_text("a thought");
    const plugins::ChatFrame frame = FrameOf(messages);
    const auto draw = [&](chat_view::Pane& pane) {
        return RenderElement(pane.Render(frame), 80, 12);
    };
    draw(a);
    draw(a);   // the second layout measures what the first laid out
    // What the reader set up: scrolled back, everything folded, the row
    // cursor on a row.
    a.OnAction("chat.scroll_up");
    a.OnAction("chat.scroll_up");
    a.OnAction("chat.toggle_collapse_all");
    draw(a);
    a.OnAction("chat.row_up");
    draw(a);
    const std::string shown = draw(a);
    REQUIRE(a.view().cached_row_count_for_test() > 0);
    REQUIRE(a.view().IsScrolledAway());
    draw(b);

    // Focus moves to tab b: a lets its rows go, b keeps its own.
    chat_view::FocusObserver observer(link);
    observer.OnFocusChanged({.tab_id = "tab-b", .view_id = "tab-b"});
    CHECK(a.view().cached_row_count_for_test() == 0);
    CHECK(b.view().cached_row_count_for_test() > 0);

    // And back: the first frame is the one the reader left, cell for cell --
    // the scroll, the fold, the cursor.
    observer.OnFocusChanged({.tab_id = "tab-a", .view_id = "tab-a"});
    CHECK(draw(a) == shown);
    CHECK(a.view().cached_row_count_for_test() > 0);
    CHECK(a.view().IsScrolledAway());
    CHECK(b.view().cached_row_count_for_test() == 0);
}

TEST_CASE("chat surface: focus on no tab, or one with no chat, drops every pane's drawn rows",
          "[chat_surface]") {
    FakeChatHost host;
    auto link = std::make_shared<chat_view::SurfaceLink>();
    chat_view::Surface surface({}, nullptr, link, host.Copier());
    auto made = surface.Make(host, "tab-a", TestTheme());
    auto& pane = static_cast<chat_view::Pane&>(*made);
    const plugins::ChatFrame frame = FrameOf({UserText(1, "hello"), AssistantText(2, "hi")});
    RenderElement(pane.Render(frame), 80, 10);
    REQUIRE(pane.view().cached_row_count_for_test() > 0);
    chat_view::FocusObserver(link).OnFocusChanged({});   // no tab focused
    CHECK(pane.view().cached_row_count_for_test() == 0);
    RenderElement(pane.Render(frame), 80, 10);
    REQUIRE(pane.view().cached_row_count_for_test() > 0);
    // A sessionless tab: its view id names no pane.
    chat_view::FocusObserver(link).OnFocusChanged({.tab_id = "tab-b", .view_id = "v2"});
    CHECK(pane.view().cached_row_count_for_test() == 0);
    // The surface gone, the link is empty and focus is nothing to act on.
    link->surface = nullptr;
    chat_view::FocusObserver(link).OnFocusChanged({.tab_id = "tab-a", .view_id = "tab-a"});
    chat_view::FocusObserver(nullptr).OnFocusChanged({.tab_id = "tab-a", .view_id = "tab-a"});
}

TEST_CASE("chat surface: a pane whose rows were dropped draws a frame without a page",
          "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto made = surface.Make(host, "tab-a", TestTheme());
    auto& pane = static_cast<chat_view::Pane&>(*made);
    RenderElement(pane.Render(FrameOf({UserText(1, "hello")})), 80, 10);
    surface.ShowOnly("tab-b");
    plugins::ChatFrame bare;   // no page: drawn as an empty chat
    bare.session_id = "s";
    bare.transcript_version = 1;
    CHECK(RenderElement(pane.Render(bare), 80, 10).find("hello") == std::string::npos);
}

TEST_CASE("chat surface: a pane out of focus lets its live reply's stream go, and replays it",
          "[chat_surface]") {
    FakeChatHost host;
    chat_view::Surface surface({}, nullptr, nullptr, host.Copier());
    auto made = surface.Make(host, "tab-a", TestTheme());
    auto& pane = static_cast<chat_view::Pane&>(*made);
    plugins::ChatFrame frame = FrameOf({UserText(1, "question")});
    plugins::ChatLiveSegment segment;
    segment.segment_id = 7;
    segment.text = std::make_shared<const std::string>("the streamed answer");
    frame.live_segments.push_back(segment);
    frame.turn_busy = true;
    CHECK(RenderElement(pane.Render(frame), 80, 10).find("the streamed answer") != std::string::npos);
    REQUIRE(pane.live_stream_count_for_test() == 1);

    surface.ShowOnly("tab-b");
    CHECK(pane.live_stream_count_for_test() == 0);
    CHECK(RenderElement(pane.Render(frame), 80, 10).find("the streamed answer") != std::string::npos);
    CHECK(pane.live_stream_count_for_test() == 1);
}
