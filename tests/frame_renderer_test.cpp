// The main frame's layout (src/client/view/frame_renderer.cpp): which rows a
// frame keeps when something is missing or space is short. The editor and the
// status bar are the rows a user must never lose -- the draft being typed and
// the session's state.

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "ftxui_harness.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/view/frame_renderer.hpp"

namespace minimal::client {
namespace {

Theme TestTheme() {
    return Theme::Parse(R"({"name": "test", "colors": {}})", ColorDepth::Truecolor);
}

// A panel view whose content is `rows` numbered lines.
class LinesPanel final : public plugins::View {
public:
    LinesPanel(std::string id, int rows) : rows_(rows) {
        spec_.id = id;
        spec_.title = std::move(id);
    }
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override {
        return ftxui::Renderer([rows = rows_, id = spec_.id] {
            ftxui::Elements lines;
            for (int i = 0; i < rows; ++i) {
                lines.push_back(ftxui::text(id + " line " + std::to_string(i)));
            }
            return ftxui::vbox(std::move(lines));
        });
    }

private:
    plugins::ViewSpec spec_;
    int rows_;
};

// A notice line that draws its messages as plain text.
class TextNoticeLine final : public plugins::NoticeLine {
public:
    ftxui::Element Render(const plugins::NoticeLineModel& model, const Theme&,
                          plugins::NoticeLineHits&) const override {
        ftxui::Elements lines;
        if (model.persistent) lines.push_back(ftxui::text(model.persistent->message));
        if (model.temporary) lines.push_back(ftxui::text(model.temporary->message));
        return ftxui::vbox(std::move(lines));
    }
};

// The status bar's one segment.
class FixedSegment final : public plugins::StatusSegment {
public:
    std::string_view id() const override { return "fixed"; }
    plugins::StatusValue Render(const plugins::TabStatus&) const override {
        return {.text = "STATUS-ROW"};
    }
};

// Everything a FrameRenderer needs, with no plugins registered but the
// panels a test adds, and a status bar of one segment.
struct FrameFixture {
    explicit FrameFixture(int height) : height(height) {
        status_segments.Register(std::make_unique<FixedSegment>());
    }

    FrameRenderer Renderer() {
        FrameRenderer::Dependencies deps{
            .app = app,
            .theme = theme,
            .focused = focused,
            .focused_details = details,
            .focused_frame = frame,
            .tab_ui = tab_ui,
            .start_view_registry = start_views,
            .status_registry = status_segments,
            .tab_bar_registry = tab_bar,
            .notice_line_registry = notice_line,
            .panel_height = kPanelHeight,
            .editor = ftxui::Renderer([] { return ftxui::text("EDITOR-ROW"); }),
            .status_format = status_format,
            .status_ids_in_format = status_ids,
            .plugin_views = plugin_views,
        };
        deps.ensure_chat_pane = [](const std::string&, TabUi&) {};
        deps.terminal_size = [w = kWidth, h = height] { return ftxui::Dimensions{w, h}; };
        return FrameRenderer(std::move(deps));
    }

    void AddPanel(const std::string& id, int rows, bool panel_focused) {
        views.push_back(std::make_unique<LinesPanel>(id, rows));
        plugins::PluginViewEntry entry{views.back().get(), views.back()->component()};
        entry.visible = true;
        entry.focused = panel_focused;
        entry.surface_id = id;
        plugin_views.push_back(std::move(entry));
    }

    std::string Draw() {
        auto renderer = Renderer();
        return minimal_test::RenderElement(renderer.Render(), kWidth, height);
    }

    static constexpr int kWidth = 80;
    static constexpr int kPanelHeight = 12;   // the ui.json default
    int height;
    AppState app{nullptr};
    Theme theme = TestTheme();
    std::string focused;
    SessionState::Snapshot details;
    plugins::ChatFrame frame;
    std::map<std::string, TabUi> tab_ui;
    plugins::StartViewRegistry start_views;
    plugins::StatusSegmentRegistry status_segments;
    plugins::TabBarRegistry tab_bar;
    plugins::NoticeLineRegistry notice_line;
    std::vector<StatusSegment> status_format{{true, "fixed"}};
    std::set<std::string> status_ids{"fixed"};
    std::vector<std::unique_ptr<plugins::View>> views;
    std::vector<plugins::PluginViewEntry> plugin_views;
};

}  // namespace

TEST_CASE("a notice raised with no tab open shows on the welcome screen until a tab takes over",
          "[frame_renderer][notice]") {
    // A trust answer that failed to save, a mistyped /theme: with only
    // per-tab notices, a tab-less screen dropped them and the prompt just
    // vanished.
    FrameFixture fixture(24);
    fixture.notice_line.Register(std::make_unique<TextNoticeLine>());
    fixture.app.AppNotice("theme: no theme named 'drakula'");
    CHECK(fixture.Draw().find("no theme named 'drakula'") != std::string::npos);

    // Esc (or a newer outcome) clears it; nothing left to clear says so.
    CHECK(fixture.app.ClearAppNotice());
    CHECK_FALSE(fixture.app.ClearAppNotice());
    CHECK(fixture.Draw().find("drakula") == std::string::npos);
}

TEST_CASE("the tab-less screen's notice expires like a tab's", "[frame_renderer][notice]") {
    AppState app(nullptr);
    app.AppNotice("saved");
    const auto shown = app.CurrentAppNotice();
    REQUIRE(shown.has_value());
    // Ticks alone do not end it before kNoticeMinVisible...
    for (int i = 0; i < kNoticeTicksDefault; ++i) app.TickAppNotice(shown->shown_at);
    CHECK(app.CurrentAppNotice().has_value());
    // ...and once both are spent, it goes.
    app.TickAppNotice(shown->shown_at + kNoticeMinVisible);
    CHECK_FALSE(app.CurrentAppNotice().has_value());
}

TEST_CASE("a focused tab the maintenance pass has not seen still paints the editor and status bar",
          "[frame_renderer]") {
    // A frame that races TabMaintenance's first pass over a new tab finds no
    // TabUi for it. That frame used to be emptyElement(): the whole screen
    // blanked, the draft being typed with it.
    FrameFixture fixture(24);
    fixture.focused = "tab-not-yet-maintained";
    fixture.details.has_earlier_messages = true;   // not fresh: the chat body path

    const std::string screen = fixture.Draw();
    CHECK(screen.find("EDITOR-ROW") != std::string::npos);
    CHECK(screen.find("STATUS-ROW") != std::string::npos);
}

TEST_CASE("open panels leave the chat body its minimum rows", "[frame_renderer]") {
    // Each panel used to be capped at panel_height on its own: two panels on
    // a 24-row terminal asked for 2 x (12 + 3) rows and the chat body -- the
    // only flex row -- was squeezed to nothing.
    FrameFixture fixture(24);
    fixture.AddPanel("first", 40, /*panel_focused=*/true);
    fixture.AddPanel("second", 40, /*panel_focused=*/false);

    const std::string screen = fixture.Draw();
    const int first_title = minimal_test::ScreenLineOf(screen, " first ");
    REQUIRE(first_title >= 0);
    CHECK(minimal_test::ScreenLineOf(screen, " second ") > first_title);
    // The welcome banner is the tab body here: everything above the first
    // panel's top border is body.
    CHECK(first_title - 1 >= kMinChatBodyRows);
    CHECK(minimal_test::ScreenLineOf(screen, "EDITOR-ROW") == 22);
    CHECK(minimal_test::ScreenLineOf(screen, "STATUS-ROW") == 23);
}

TEST_CASE("a panel with no room for one row of content is not drawn; the focused one stays",
          "[frame_renderer]") {
    // 12 rows: editor + status bar + the body's minimum leave 5 -- one
    // panel's chrome and two rows of content, not two panels.
    FrameFixture fixture(12);
    fixture.AddPanel("unfocused", 40, /*panel_focused=*/false);
    fixture.AddPanel("focused", 40, /*panel_focused=*/true);

    const std::string screen = fixture.Draw();
    CHECK(minimal_test::ScreenLineOf(screen, " focused ") >= kMinChatBodyRows);
    CHECK(minimal_test::ScreenLineOf(screen, " unfocused ") == -1);
    CHECK(minimal_test::ScreenLineOf(screen, "EDITOR-ROW") == 10);
    CHECK(minimal_test::ScreenLineOf(screen, "STATUS-ROW") == 11);
}

}  // namespace minimal::client
