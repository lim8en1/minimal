// The main frame's layout (src/client/view/frame_renderer.cpp): which rows a
// frame keeps when something is missing or space is short. The editor and the
// status bar are the rows a user must never lose -- the draft being typed and
// the session's state.

#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/testing/client/ftxui_harness.hpp"
#include "minimal/client/plugins/plugin_view_entry.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/sdk/policy.hpp"
#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/state.hpp"
#include "minimal/client/view/frame_renderer.hpp"
#include "minimal/client/view/tab_activity.hpp"

namespace minimal::client {
namespace {

Theme TestTheme() {
    return Theme::Parse(R"({"name": "test", "colors": {}})", ColorDepth::Truecolor);
}

// A panel (or side) view whose content is `rows` numbered lines.
class LinesPanel final : public plugins::View {
public:
    LinesPanel(std::string id, int rows,
               plugins::ViewPlacement placement = plugins::ViewPlacement::Panel)
        : rows_(rows) {
        spec_.id = id;
        spec_.title = std::move(id);
        spec_.placement = placement;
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

// A view whose render always throws.
class ThrowingView final : public plugins::View {
public:
    explicit ThrowingView(plugins::ViewPlacement placement) {
        spec_.id = "throws";
        spec_.title = "throws";
        spec_.placement = placement;
    }
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Component component() override {
        return ftxui::Renderer([]() -> ftxui::Element { throw std::runtime_error("boom"); });
    }

private:
    plugins::ViewSpec spec_;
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
            .focused_view = focused,
            .focused_details = details,
            .focused_frame = frame,
            .tab_ui = tab_ui,
            .start_view_registry = start_views,
            .status_registry = status_segments,
            .tab_bar_registry = tab_bar,
            .notice_line_registry = notice_line,
            .panel_height = kPanelHeight,
            // What the editor reads as it renders (HostUi::MainColumns).
            .editor = ftxui::Renderer([this] {
                editor_columns = main_columns;
                return ftxui::text("EDITOR-ROW");
            }),
            .status_format = status_format,
            .status_ids_in_format = status_ids,
            .plugin_views = plugin_views,
        };
        deps.ensure_chat_pane = [](const std::string&, TabUi&) {};
        deps.terminal_size = [w = width, h = height] { return ftxui::Dimensions{w, h}; };
        deps.side_width = side_width;
        // What each docked view and the editor were told while they rendered.
        deps.panel_rows = [this](int rows) {
            if (rows > 0) told_rows.push_back(rows);
        };
        deps.main_columns = [this](int columns) { main_columns = columns; };
        return FrameRenderer(std::move(deps));
    }

    void AddPanel(const std::string& id, int rows, bool panel_focused,
                  plugins::ViewPlacement placement = plugins::ViewPlacement::Panel) {
        views.push_back(std::make_unique<LinesPanel>(id, rows, placement));
        plugins::PluginViewEntry entry{views.back().get(), views.back()->component()};
        entry.visible = true;
        entry.focused = panel_focused;
        entry.surface_id = id;
        plugin_views.push_back(std::move(entry));
    }

    std::string Draw() {
        auto renderer = Renderer();
        return minimal::testing::RenderElement(renderer.Render(), width, height);
    }

    // The frame as cells: one string per row, one character per cell, so a
    // column is an index (borders are multi-byte in the text form).
    std::vector<std::string> Cells() {
        auto renderer = Renderer();
        ftxui::Screen screen(width, height);
        ftxui::Render(screen, renderer.Render());
        std::vector<std::string> out;
        for (int y = 0; y < height; ++y) {
            std::string row;
            for (int x = 0; x < width; ++x) {
                const std::string& cell = screen.PixelAt(x, y).character;
                row += cell.size() == 1 ? cell[0] : (cell.empty() ? ' ' : '#');
            }
            out.push_back(std::move(row));
        }
        return out;
    }

    static constexpr int kWidth = 80;
    int width = kWidth;
    int side_width = kDefaultSidePanelColumns;
    std::vector<int> told_rows;
    int main_columns = 0;
    int editor_columns = 0;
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

TEST_CASE("the status bar names only a tool that is still running", "[frame_renderer][status]") {
    // A finished row stays until the turn ends: naming the first row read
    // "running read…" through the prefill after the read was done.
    const auto row = [](std::string name, bool running, bool background = false) {
        ToolExecutionState tool;
        tool.tool_name = std::move(name);
        tool.started = running;
        tool.is_background = background;
        return tool;
    };
    std::vector<ToolExecutionState> tools;
    std::string command;
    CHECK(RunningToolName(tools, command).empty());

    tools = {row("read", false)};
    CHECK(RunningToolName(tools, command).empty());   // the prefill after it: nothing runs

    tools = {row("read", false), row("grep", true), row("bash", true)};
    CHECK(RunningToolName(tools, command) == "grep");   // the first one still running

    // Unnamed, it is "tool", as its row says -- not nothing running.
    tools = {row("", true)};
    CHECK(RunningToolName(tools, command) == "tool");

    // A background task outlives its turn; it is not what the turn is doing.
    tools = {row("bash", true, /*background=*/true)};
    CHECK(RunningToolName(tools, command).empty());

    // A /-command's script, when no tool call runs.
    command = "build";
    CHECK(RunningToolName(tools, command) == "build");
    tools.push_back(row("edit", true));
    CHECK(RunningToolName(tools, command) == "edit");
}

TEST_CASE("the status bar's activity is the shown member's, not its unit's",
          "[frame_renderer][status]") {
    // A child the chat shows, waiting on its model, while its parent's
    // spawn_subagent call runs: the tab row carries every attached member's
    // tools, and the bar read "running spawn_subagent…" beside the child's
    // own preset and tokens.
    ToolExecutionState spawn;
    spawn.tool_name = "spawn_subagent";
    spawn.started = true;
    AppState::TabSnapshot tab;
    tab.tab_id = "tab";
    tab.session_id = "child";
    tab.state = SessionStateKind::Working;
    tab.tools = {spawn};   // the parent's, merged into the unit's tab row
    SessionState::Snapshot details;
    details.session_id = "child";

    auto status = FocusedTabStatus("tab", {tab}, details);
    CHECK(status.state == "working");
    CHECK(status.running_tool.empty());

    // The child's own call is named.
    ToolExecutionState grep;
    grep.tool_name = "grep";
    grep.started = true;
    details.tools = {grep};
    status = FocusedTabStatus("tab", {tab}, details);
    CHECK(status.running_tool == "grep");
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

namespace {

class BannerStartView final : public plugins::StartView {
public:
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Element Render(const std::string&, const Theme&) const override {
        return ftxui::text("START-BANNER");
    }

private:
    plugins::ViewSpec spec_{"banner", "Banner"};
};

}  // namespace

TEST_CASE("a live turn with no text yet is not a fresh session's banner", "[frame_renderer]") {
    // has_streaming_text is the flat text alone: a tool- or thinking-only
    // live turn, its busy state over before its page landed, drew the start
    // banner over its own rows.
    FrameFixture fixture(24);
    fixture.start_views.Register(std::make_unique<BannerStartView>());
    fixture.focused = "tab-1";
    CHECK(fixture.Draw().find("START-BANNER") != std::string::npos);   // fresh: the banner

    LiveTurnSegment tool;
    tool.kind = LiveTurnSegment::Kind::Tool;
    fixture.details.live_segments.push_back(tool);
    CHECK(fixture.Draw().find("START-BANNER") == std::string::npos);
}

TEST_CASE("open panels leave the chat body its minimum rows", "[frame_renderer]") {
    // Each panel used to be capped at panel_height on its own: two panels on
    // a 24-row terminal asked for 2 x (12 + 3) rows and the chat body -- the
    // only flex row -- was squeezed to nothing.
    FrameFixture fixture(24);
    fixture.AddPanel("first", 40, /*panel_focused=*/true);
    fixture.AddPanel("second", 40, /*panel_focused=*/false);

    const std::string screen = fixture.Draw();
    const int first_title = minimal::testing::ScreenLineOf(screen, " first ");
    REQUIRE(first_title >= 0);
    CHECK(minimal::testing::ScreenLineOf(screen, " second ") > first_title);
    // The welcome banner is the tab body here: everything above the first
    // panel's top border is body.
    CHECK(first_title - 1 >= kMinChatBodyRows);
    CHECK(minimal::testing::ScreenLineOf(screen, "EDITOR-ROW") == 22);
    CHECK(minimal::testing::ScreenLineOf(screen, "STATUS-ROW") == 23);
}

TEST_CASE("a panel with no room for one row of content is not drawn; the focused one stays",
          "[frame_renderer]") {
    // 12 rows: editor + status bar + the body's minimum leave 5 -- one
    // panel's chrome and two rows of content, not two panels.
    FrameFixture fixture(12);
    fixture.AddPanel("unfocused", 40, /*panel_focused=*/false);
    fixture.AddPanel("focused", 40, /*panel_focused=*/true);

    const std::string screen = fixture.Draw();
    CHECK(minimal::testing::ScreenLineOf(screen, " focused ") >= kMinChatBodyRows);
    CHECK(minimal::testing::ScreenLineOf(screen, " unfocused ") == -1);
    CHECK(minimal::testing::ScreenLineOf(screen, "EDITOR-ROW") == 10);
    CHECK(minimal::testing::ScreenLineOf(screen, "STATUS-ROW") == 11);
}

// --- the side column (ViewPlacement::Side) --------------------------------------

namespace {

// Where `needle` starts in the cell rows: {row, column}, or {-1, -1}.
std::pair<int, int> CellOf(const std::vector<std::string>& cells, const std::string& needle) {
    for (std::size_t y = 0; y < cells.size(); ++y) {
        if (const auto x = cells[y].find(needle); x != std::string::npos) {
            return {static_cast<int>(y), static_cast<int>(x)};
        }
    }
    return {-1, -1};
}

}  // namespace

TEST_CASE("LayOutSide docks the side view on a wide terminal and overlays it on a narrow one",
          "[frame_renderer][side]") {
    using Mode = SideLayout::Mode;
    const auto check = [](int columns, int width, bool focused, Mode mode, int side, int main) {
        const SideLayout layout = LayOutSide(columns, width, focused);
        INFO(columns << " columns, width " << width << (focused ? ", focused" : ""));
        CHECK(layout.mode == mode);
        CHECK(layout.columns == side);
        CHECK(layout.main_columns == main);
    };
    // Wide enough: a column of its own, focused or not.
    check(160, 32, false, Mode::kDocked, 32, 128);
    check(kSidePanelOverlayBelowColumns, 32, false, Mode::kDocked, 32, 68);
    check(kSidePanelOverlayBelowColumns, 32, true, Mode::kDocked, 32, 68);
    // One column under the threshold: over the chat, and only while it has
    // the keyboard -- otherwise not drawn, and the chat keeps the width.
    check(kSidePanelOverlayBelowColumns - 1, 32, true, Mode::kOverlay, 32, 99);
    check(kSidePanelOverlayBelowColumns - 1, 32, false, Mode::kHidden, 0, 99);
    check(80, 32, true, Mode::kOverlay, 32, 80);
    // A width that would leave the chat too little overlays on a wide
    // terminal too; at the floor it still docks.
    check(110, 110 - kMinMainColumnsBesideSide + 1, true, Mode::kOverlay, 71, 110);
    check(110, 110 - kMinMainColumnsBesideSide, false, Mode::kDocked, 70, 40);
    // An overlay never outgrows the terminal.
    check(30, 40, true, Mode::kOverlay, 30, 30);
    // A terminal that does not say its width docks; the rest's width is unknown.
    check(0, 32, false, Mode::kDocked, 32, 0);
}

TEST_CASE("a docked side view takes the left column; the chat, panels and editor sit beside it",
          "[frame_renderer][side]") {
    FrameFixture fixture(24);
    fixture.width = 120;
    fixture.AddPanel("side", 40, /*panel_focused=*/false, plugins::ViewPlacement::Side);
    fixture.AddPanel("bottom", 3, /*panel_focused=*/false);

    const auto cells = fixture.Cells();
    // The side view's title at the left edge, inside its border, from the top
    // row (no tab bar here) down to the row above the status bar.
    CHECK(CellOf(cells, " side ") == std::pair{1, 1});
    CHECK(cells[0][0] != ' ');
    CHECK(cells[22][0] != ' ');
    // The editor, the panel and the body start right of it; the status bar
    // keeps the full width.
    CHECK(CellOf(cells, "EDITOR-ROW") == std::pair{22, kDefaultSidePanelColumns});
    CHECK(CellOf(cells, " bottom ").second == kDefaultSidePanelColumns + 1);
    CHECK(CellOf(cells, "STATUS-ROW").first == 23);
    CHECK(CellOf(cells, "STATUS-ROW").second < kDefaultSidePanelColumns);
    // What each was told while it rendered: the side view its full height
    // less its chrome (24 - status bar - 3); the editor the columns beside it.
    REQUIRE_FALSE(fixture.told_rows.empty());
    CHECK(fixture.told_rows.front() == 20);
    CHECK(fixture.editor_columns == 120 - kDefaultSidePanelColumns);
    CHECK(fixture.plugin_views[0].drawn);
    CHECK(fixture.plugin_views[1].drawn);
}

TEST_CASE("side_panel.width sets the docked column's width", "[frame_renderer][side]") {
    FrameFixture fixture(24);
    fixture.width = 120;
    fixture.side_width = 50;
    fixture.AddPanel("side", 5, /*panel_focused=*/false, plugins::ViewPlacement::Side);

    const auto cells = fixture.Cells();
    CHECK(CellOf(cells, "EDITOR-ROW") == std::pair{22, 50});
    CHECK(fixture.editor_columns == 70);
}

TEST_CASE("under the threshold a side view is drawn over the chat, and only while focused",
          "[frame_renderer][side]") {
    FrameFixture fixture(24);
    fixture.width = 80;
    fixture.AddPanel("side", 5, /*panel_focused=*/false, plugins::ViewPlacement::Side);

    // Not focused: not drawn at all, and the editor has the full width.
    auto cells = fixture.Cells();
    CHECK(CellOf(cells, " side ").first == -1);
    CHECK(CellOf(cells, "EDITOR-ROW") == std::pair{22, 0});
    CHECK(fixture.editor_columns == 80);
    CHECK_FALSE(fixture.plugin_views[0].drawn);

    // Focused: drawn over the left of the frame, the cells under it cleared;
    // the editor keeps the terminal's width beneath it.
    fixture.plugin_views[0].focused = true;
    cells = fixture.Cells();
    CHECK(CellOf(cells, " side ") == std::pair{1, 1});
    CHECK(CellOf(cells, "side line 0").second == 1);
    CHECK(CellOf(cells, "EDITOR-ROW").first == -1);   // under the overlay
    CHECK(cells[22].substr(kDefaultSidePanelColumns).find_first_not_of(' ') ==
          std::string::npos);
    CHECK(CellOf(cells, "STATUS-ROW").first == 23);   // the status bar is never covered
    CHECK(fixture.editor_columns == 80);
    CHECK(fixture.plugin_views[0].drawn);
}

TEST_CASE("a focused side view that cannot draw gives the keyboard back to the prompt",
          "[frame_renderer][side]") {
    // Keys sent to a view nobody sees are lost -- and one disabled after
    // repeated throws would have held them for good.
    FrameFixture fixture(24);
    fixture.width = 120;
    fixture.views.push_back(std::make_unique<ThrowingView>(plugins::ViewPlacement::Side));
    plugins::PluginViewEntry entry{fixture.views.back().get(),
                                   fixture.views.back()->component()};
    entry.visible = true;
    entry.focused = true;
    entry.surface_id = "throws";
    fixture.plugin_views.push_back(std::move(entry));

    const auto cells = fixture.Cells();
    CHECK(CellOf(cells, "EDITOR-ROW") == std::pair{22, 0});   // no column beside it
    CHECK(fixture.editor_columns == 120);
    CHECK_FALSE(fixture.plugin_views[0].drawn);
    CHECK_FALSE(fixture.plugin_views[0].focused);
    CHECK(fixture.plugin_views[0].visible);   // still open: it may draw next time
}

TEST_CASE("only one side view is drawn, and one with no component is skipped",
          "[frame_renderer][side]") {
    FrameFixture fixture(24);
    fixture.width = 120;
    fixture.AddPanel("first", 5, /*panel_focused=*/false, plugins::ViewPlacement::Side);
    fixture.AddPanel("second", 5, /*panel_focused=*/false, plugins::ViewPlacement::Side);
    fixture.plugin_views[0].component = nullptr;

    const auto cells = fixture.Cells();
    CHECK(CellOf(cells, " first ").first == -1);
    CHECK(CellOf(cells, " second ") == std::pair{1, 1});
}

// --- null Elements and the keyboard of a panel not drawn ---------------------

namespace {

// A start view that draws nothing: a null Element.
class NullStartView final : public plugins::StartView {
public:
    NullStartView() { spec_.id = "null-start"; }
    const plugins::ViewSpec& spec() const override { return spec_; }
    ftxui::Element Render(const std::string&, const Theme&) const override { return nullptr; }

private:
    plugins::ViewSpec spec_;
};

}  // namespace

TEST_CASE("a start view drawing a null Element is skipped, never decorated",
          "[frame_renderer]") {
    // It was decorated (| center) and the null dereferenced.
    FrameFixture fixture(24);
    fixture.start_views.Register(std::make_unique<NullStartView>());
    const std::string screen = fixture.Draw();
    CHECK(minimal::testing::ScreenLineOf(screen, "EDITOR-ROW") >= 0);
}

TEST_CASE("a focused panel that cannot draw, or has no room, gives the keyboard back",
          "[frame_renderer]") {
    // It kept `focused`, and FocusedPanel() sent every key to a panel no one saw.
    FrameFixture throwing(24);
    throwing.views.push_back(std::make_unique<ThrowingView>(plugins::ViewPlacement::Panel));
    plugins::PluginViewEntry entry{throwing.views.back().get(), throwing.views.back()->component()};
    entry.visible = true;
    entry.focused = true;
    entry.surface_id = "throws";
    throwing.plugin_views.push_back(std::move(entry));
    (void)throwing.Draw();
    CHECK_FALSE(throwing.plugin_views[0].focused);
    CHECK(throwing.plugin_views[0].visible);

    // 6 rows: no panel has a row of content.
    FrameFixture cramped(6);
    cramped.AddPanel("only", 40, /*panel_focused=*/true);
    (void)cramped.Draw();
    CHECK_FALSE(cramped.plugin_views[0].focused);
}

}  // namespace minimal::client
