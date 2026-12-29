// Pure-logic tier for the tab bar's overflow rule (src/client/view/tab_bar.{hpp,cpp}):
// ComputeTabBarWindow decides which contiguous slice of tabs to show and how
// many are hidden on each side, with no FTXUI involved (ARCHITECTURE.md
// "Testing": render output itself is not unit-tested, the logic behind it is).
// The bar's render is checked for what it says (its labels), not its look.

#include <catch2/catch_test_macros.hpp>

#include <ftxui/dom/node.hpp>
#include <ftxui/screen/screen.hpp>

#include "minimal/client/sdk/theme.hpp"
#include "minimal/client/state.hpp"
#include "tab_bar.hpp"
#include "minimal/client/view/tab_activity.hpp"

using minimal::client::AppState;
using minimal::client::tab_bar::ComputeTabBarWindow;
using minimal::client::tab_bar::TabBarWindow;

TEST_CASE("everything fits: no hidden tabs, no markers reserved", "[tab_bar]") {
    // 5 tabs of width 10 each == 50; well under a generous budget.
    const std::vector<int> widths(5, 10);
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/200,
                                            /*focused_index=*/2, /*marker_width=*/5);
    CHECK(window.visible_start == 0);
    CHECK(window.visible_end == 5);
    CHECK(window.hidden_before == 0);
    CHECK(window.hidden_after == 0);
}

TEST_CASE("overflow grows a window around the focused tab", "[tab_bar]") {
    // 10 tabs of width 10 each == 100. Budget 40 with a 5-wide marker: the
    // focused tab (index 5) plus both markers leaves 40 - 10 - 5 - 5 = 20
    // for growth, i.e. two more tabs total (one on each side, or two on
    // one side) at 10 each.
    const std::vector<int> widths(10, 10);
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/40,
                                            /*focused_index=*/5, /*marker_width=*/5);
    // Focused tab must always be inside the visible window.
    CHECK(window.visible_start <= 5);
    CHECK(window.visible_end > 5);
    // Exactly 2 tabs shown beyond the focused one (3 total), matching the
    // 20-unit growth budget computed above.
    CHECK(window.visible_end - window.visible_start == 3);
    CHECK(window.hidden_before == window.visible_start);
    CHECK(window.hidden_after == 10 - window.visible_end);
    CHECK((window.hidden_before > 0 || window.hidden_after > 0));
}

TEST_CASE("the focused tab is NEVER hidden, even at the very end of the list",
         "[tab_bar]") {
    // Focused tab is the LAST one (index 9): growth can only go left, and
    // the right marker must never appear (there is nothing after index 9
    // to hide).
    const std::vector<int> widths(10, 10);
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/40,
                                            /*focused_index=*/9, /*marker_width=*/5);
    CHECK(window.visible_end == 10);   // includes the focused (last) tab
    CHECK(window.hidden_after == 0);   // nothing after it to hide
    CHECK(window.hidden_before > 0);   // but earlier tabs don't all fit
}

TEST_CASE("a marker's width is reclaimed the instant its side reaches the list edge",
         "[tab_bar]") {
    // 6 tabs of width 10, focused at index 0 (the FIRST tab): there is
    // nothing to hide on the left from the start, so growth should use the
    // reclaimed left-marker width to show MORE tabs on the right than a
    // naive "always reserve both markers" rule would allow.
    // Budget 40, marker 5: focused (10) + right marker (5) = 15 spent
    // immediately; NO left marker needed since start==0 already. 25
    // remaining -> 2 more tabs (20) fit, a 3rd (30 total) does not.
    const std::vector<int> widths(6, 10);
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/40,
                                            /*focused_index=*/0, /*marker_width=*/5);
    CHECK(window.visible_start == 0);
    CHECK(window.hidden_before == 0);
    CHECK(window.visible_end == 3);   // tabs 0,1,2 -- reclaimed width let a 3rd tab in
    CHECK(window.hidden_after == 3);
}

TEST_CASE("even the focused tab plus both markers doesn't fit: degrade to just it, "
         "no markers",
         "[tab_bar]") {
    const std::vector<int> widths(5, 100);   // huge cells
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/20,
                                            /*focused_index=*/2, /*marker_width=*/5);
    CHECK(window.visible_start == 2);
    CHECK(window.visible_end == 3);
    // hidden counts are ZEROED in the degenerate branch: at this width the
    // markers themselves would eat the one visible cell, and the old true
    // counts made RenderTabBar draw them anyway, contradicting the documented
    // "no markers" degradation.
    CHECK(window.hidden_before == 0);
    CHECK(window.hidden_after == 0);
}

TEST_CASE("an out-of-range focused_index is clamped, not undefined behavior",
         "[tab_bar]") {
    const std::vector<int> widths(3, 10);
    const auto window = ComputeTabBarWindow(widths, /*available_width=*/200,
                                            /*focused_index=*/99, /*marker_width=*/5);
    CHECK(window.visible_start == 0);
    CHECK(window.visible_end == 3);
    // Past the end clamps to the last tab, not the first: the window that
    // overflows is the one around it.
    const std::vector<int> many(10, 10);
    const auto clamped = ComputeTabBarWindow(many, /*available_width=*/40,
                                             /*focused_index=*/99, /*marker_width=*/5);
    CHECK(clamped.visible_end == 10);
    CHECK(clamped.hidden_after == 0);
}

TEST_CASE("an empty tab list produces an empty window", "[tab_bar]") {
    const auto window = ComputeTabBarWindow({}, /*available_width=*/200,
                                            /*focused_index=*/0, /*marker_width=*/5);
    CHECK(window.visible_start == 0);
    CHECK(window.visible_end == 0);
    CHECK(window.hidden_before == 0);
    CHECK(window.hidden_after == 0);
}

namespace {

minimal::client::plugins::TabActivity BarTab(std::string id, std::string name,
                                             bool focused = false) {
    minimal::client::plugins::TabActivity tab;
    tab.tab_id = std::move(id);
    tab.display_name = std::move(name);
    tab.focused = focused;
    tab.state = "idle";
    return tab;
}

std::string Draw(const ftxui::Element& element) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(1));
    ftxui::Render(screen, element);   // the layout pass fills the boxes
    return screen.ToString();
}

const minimal::client::Theme& BarTheme() {
    static const auto theme = minimal::client::Theme::Parse(R"({"name":"t","colors":{}})",
                                                             minimal::client::ColorDepth::Truecolor);
    return theme;
}

}  // namespace

TEST_CASE("tab bar hit boxes map a click to the tab under it", "[tab_bar]") {
    minimal::client::plugins::TabBarModel model;
    model.tabs = {BarTab("tab-a", "alpha", /*focused=*/true), BarTab("tab-b", "beta")};
    minimal::client::plugins::TabBarHits hits;
    const auto bar = minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits);
    REQUIRE(bar != nullptr);
    (void)Draw(bar);
    REQUIRE(hits.cells.size() == 2);
    const auto& first = *hits.cells[0].second;
    const auto& second = *hits.cells[1].second;
    CHECK(hits.TabAt(first.x_min, 0) == "tab-a");
    CHECK(hits.TabAt(second.x_max, 0) == "tab-b");
    CHECK(hits.TabAt(79, 0).empty());   // past the last cell
}

TEST_CASE("tab bar: an unnamed tab reads as a new session", "[tab_bar]") {
    // Core leaves an unnamed tab's display_name empty (TabStatus's contract);
    // the placeholder is the bar's own, not core's.
    minimal::client::plugins::TabBarModel model;
    model.tabs = {BarTab("tab-a", "", /*focused=*/true), BarTab("tab-b", "beta")};
    minimal::client::plugins::TabBarHits hits;
    const auto bar = minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits);
    REQUIRE(bar != nullptr);
    CHECK(Draw(bar).find("1 new session") != std::string::npos);
}

TEST_CASE("tab bar: a name of only control characters reads as unnamed, not blank",
          "[tab_bar]") {
    minimal::client::plugins::TabBarModel model;
    auto group = BarTab("tab-g", "\n\t", /*focused=*/true);
    group.unit_kind = "group";
    group.selected_title = "\r\n";
    auto solo = BarTab("tab-s", "beta");
    solo.selected_title = "\x1b";   // strips to nothing: no member part at all
    model.tabs = {group, solo};
    minimal::client::plugins::TabBarHits hits;
    const auto bar = minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits);
    REQUIRE(bar != nullptr);
    const std::string row = Draw(bar);
    INFO(row);
    CHECK(row.find("1 new session \u203a run") != std::string::npos);
    CHECK(row.find("2 beta \u203a") == std::string::npos);
}

TEST_CASE("tab bar: hidden for a lone tab of one session, shown once it has runs",
          "[tab_bar]") {
    minimal::client::plugins::TabBarModel model;
    model.tabs = {BarTab("a", "alpha", true)};
    minimal::client::plugins::TabBarHits hits;
    CHECK(minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits) == nullptr);
    // The unit has two runs besides its root, and the chat shows one of them:
    // which chat this is, and how many there are.
    model.tabs[0].members = 2;
    model.tabs[0].selected_title = "explore-api";
    const auto bar = minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits);
    REQUIRE(bar != nullptr);
    const std::string row = Draw(bar);
    INFO(row);
    CHECK(row.find("alpha \u203a explore-api") != std::string::npos);
    CHECK(row.find("+2") != std::string::npos);
}

TEST_CASE("tab bar: attention is a '!', a run group a '⧉' showing one member", "[tab_bar]") {
    minimal::client::plugins::TabBarModel model;
    auto waiting = BarTab("w", "waiter");
    waiting.state = "waiting";
    waiting.attention = true;
    auto group = BarTab("g", "review-main");
    group.unit_kind = "group";
    group.members = 3;
    group.selected_title = "node-auth";
    model.tabs = {BarTab("a", "alpha", true), waiting, group};
    minimal::client::plugins::TabBarHits hits;
    const std::string row = Draw(minimal::client::tab_bar::Bar().Render(model, BarTheme(), hits));
    INFO(row);
    const auto waiter = row.find("waiter");
    REQUIRE(waiter != std::string::npos);
    CHECK(row.find('!', waiter) < row.find("review-main"));   // the mark rides the waiting tab
    CHECK(row.find("\u29c9") != std::string::npos);
    CHECK(row.find("review-main \u203a node-auth +3") != std::string::npos);
}

// A session name is the user's or a titler's text: a newline in it must not
// turn the one-row bar into two.
TEST_CASE("a tab name's control characters are dropped: the bar stays one row",
          "[tab_bar]") {
    minimal::client::plugins::TabBarModel model;
    model.tabs.push_back({.tab_id = "t1", .display_name = "first\nline", .focused = true});
    model.tabs.push_back({.tab_id = "t2", .display_name = "other"});
    const auto theme = minimal::client::Theme::Parse(R"({"name":"test","colors":{}})",
                                                     minimal::client::ColorDepth::Truecolor);
    minimal::client::plugins::TabBarHits hits;
    auto bar = minimal::client::tab_bar::Bar().Render(model, theme, hits);
    REQUIRE(bar != nullptr);
    bar->ComputeRequirement();
    CHECK(bar->requirement().min_y == 1);
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(80), ftxui::Dimension::Fixed(2));
    ftxui::Render(screen, bar);
    CHECK(screen.ToString().find("firstline") != std::string::npos);
}
