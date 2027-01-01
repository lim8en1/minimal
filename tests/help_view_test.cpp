// help-view (plugins/client/help-view): the key bindings and /-commands
// overlays, over the host's reads and the widget kit.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <unordered_map>
#include <vector>

#include "help_view.hpp"
#include "minimal/client/keymap_help_model.hpp"
#include "minimal/testing/client/ftxui_harness.hpp"
#include "widget_kit_fixture.hpp"

using namespace minimal;
using help_view::BuildCommandRows;
using help_view::BuildKeymapRows;

namespace {

// Bindings as the host hands them over: core's vocabulary on each.
std::vector<client::plugins::KeyBindingInfo> Bindings(
    const std::unordered_map<std::string, std::string>& keys) {
    std::vector<client::plugins::KeyBindingInfo> out;
    for (const auto& [id, key] : keys) {
        const auto info = client::DescribeKeyAction(id);
        out.push_back({id, key, info.description, info.group, info.order});
    }
    return out;
}

const std::unordered_map<std::string, std::string> kKeys = {
    {"tab.next", "alt+down"}, {"app.quit", "ctrl+q"}, {"agent.picker", "alt+g"}};

// The host, as far as the overlays see it.
class FakeHost final : public client::plugins::HostUi, public client::plugins::HostActions {
public:
    void RequestRedraw() override {}
    void ShowView(const std::string& id) override { shown.push_back(id); }
    void CloseView(const std::string& id) override { closed.push_back(id); }
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<client::plugins::KeyBindingInfo> KeyBindings() const override { return Bindings(keys); }
    std::vector<client::CommandCatalogEntry> CommandCatalog() const override { return catalog; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    void InsertPrompt(const std::string& text) override { inserted.push_back(text); }
    void SetTheme(const std::string&) override {}
    void ChooseAgent(const std::string&) override {}
    void ChooseModel(const std::string&) override {}
    void ChooseDefaultModel(const std::string&) override {}
    void ChooseDefaultAgent(const std::string&) override {}
    void SetSubagentModel(const std::string&) override {}
    void NewTab() override {}
    void OpenSession(const std::string&, bool) override {}
    void SelectMember(const std::string&) override {}
    void SetClientPluginEnabled(const std::string&, bool,
                                std::function<void(const std::string&)>) override {}

    std::unordered_map<std::string, std::string> keys = kKeys;
    std::vector<client::CommandCatalogEntry> catalog;
    std::vector<std::string> shown, closed, inserted;
};

client::Theme TestTheme() {
    return client::Theme::Parse(R"({"name":"test","colors":{}})", client::ColorDepth::Truecolor);
}

}  // namespace

TEST_CASE("keymap rows: grouped by area, key column first, described in words", "[help_view]") {
    const auto rows = BuildKeymapRows(Bindings(kKeys), "");
    REQUIRE(rows.size() == 6);
    CHECK(rows[0].header);
    CHECK(rows[0].label == " tabs");
    CHECK(rows[1].id == "tab.next");
    CHECK(rows[1].label == "alt+down  next tab");
    CHECK(rows[2].label == " open");
    CHECK(rows[3].id == "agent.picker");
    CHECK(rows[3].label == "alt+g     switch agent");  // key column padded to the widest
    CHECK(rows[4].label == " app");
    CHECK(rows[5].id == "app.quit");
    CHECK_FALSE(rows[5].header);
}

TEST_CASE("keymap rows: within a group, core's curated order -- not the alphabet",
          "[help_view]") {
    const auto rows = BuildKeymapRows(
        Bindings({{"tab.goto.2", "alt+2"}, {"tab.close", "ctrl+w"}, {"tab.previous", "alt+up"},
                  {"tab.next", "alt+down"}, {"member.next", "alt+."}}),
        "");
    REQUIRE(rows.size() == 6);
    CHECK(rows[1].id == "tab.next");
    CHECK(rows[2].id == "tab.previous");
    CHECK(rows[3].id == "tab.goto.2");
    CHECK(rows[4].id == "tab.close");
    CHECK(rows[5].id == "member.next");
}

TEST_CASE("keymap rows: the filter matches the id, the key or the description",
          "[help_view]") {
    SECTION("on the id and the description alike") {
        const auto rows = BuildKeymapRows(Bindings(kKeys), "TAB");
        REQUIRE(rows.size() == 2);  // the "tabs" header + tab.next
        CHECK(rows[1].id == "tab.next");
    }
    SECTION("on the key") {
        CHECK(BuildKeymapRows(Bindings(kKeys), "ALT").size() == 4);  // two groups, one each
    }
    SECTION("on the description only") {
        const auto rows = BuildKeymapRows(Bindings(kKeys), "switch");
        REQUIRE(rows.size() == 2);
        CHECK(rows[1].id == "agent.picker");
    }
    SECTION("no match: no rows, not even headers") {
        CHECK(BuildKeymapRows(Bindings(kKeys), "nonexistent").empty());
    }
}

TEST_CASE("keymap rows: a view's toggle is listed under views, last", "[help_view]") {
    const auto rows = BuildKeymapRows(Bindings({{"config", "ctrl+k"}, {"app.quit", "ctrl+q"}}), "");
    REQUIRE(rows.size() == 4);
    CHECK(rows[2].label == " views");
    CHECK(rows[3].label == "ctrl+k  config");
}

TEST_CASE("command rows: every entry, with what kind it is, filtered case-insensitively",
          "[help_view]") {
    std::vector<client::CommandCatalogEntry> entries;
    for (int i = 0; i < 15; ++i) {
        entries.push_back({.name = "cmd" + std::to_string(i), .summary = "summary"});
    }
    entries.push_back({.name = "review", .summary = "review the diff", .submits_prompt = true});
    entries.push_back({.name = "cost", .summary = "spend so far", .runs_beside_turn = true});
    const auto rows = BuildCommandRows(entries, "");
    REQUIRE(rows.size() == 17);
    CHECK(rows[15].label == "/review  review the diff  (submits a prompt as your turn)");
    CHECK(rows[16].label == "/cost  spend so far  (runs during a turn)");
    CHECK(rows[16].id == "cost");
    REQUIRE(BuildCommandRows(entries, "SPEND").size() == 1);
    // The notes are not matched: "turn" is in every annotated row's note.
    CHECK(BuildCommandRows(entries, "turn").empty());
}

TEST_CASE("keymap rows: the key column keeps its width while filtering", "[help_view]") {
    // agent.picker's "alt+g" is padded to "alt+down"'s width even when the
    // filter hides tab.next: the descriptions stay where they were.
    const auto rows = BuildKeymapRows(Bindings(kKeys), "switch");
    REQUIRE(rows.size() == 2);
    CHECK(rows[1].label == "alt+g     switch agent");
}

TEST_CASE("the commands overlay: Enter puts the command in the prompt and closes",
          "[help_view]") {
    FakeHost host;
    host.catalog = {{.name = "compact", .summary = "summarize"},
                    {.name = "clear", .summary = "start over"}};
    help_view::CommandsView view({&host, &host, &minimal_test::CoreWidgetKit()});
    view.OnTheme(TestTheme());
    auto component = view.component();
    view.OnShow();
    const std::string frame = minimal::testing::RenderFrame(component, 100, 24);
    CHECK(frame.find("/compact") != std::string::npos);
    CHECK(frame.find("enter: insert") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    CHECK(host.inserted == std::vector<std::string>{"/compact "});
    CHECK(host.closed == std::vector<std::string>{help_view::kCommandsViewId});

    // Each open reads the focused tab's catalog afresh.
    host.catalog = {{.name = "cost", .summary = "spend"}};
    view.OnShow();
    CHECK(minimal::testing::RenderFrame(component, 100, 24).find("/cost") != std::string::npos);
    CHECK(minimal::testing::RenderFrame(component, 100, 24).find("/compact") == std::string::npos);
}

TEST_CASE("the keymap overlay: the host's bindings; Enter or Escape closes it", "[help_view]") {
    FakeHost host;
    help_view::KeymapView view({&host, &host, &minimal_test::CoreWidgetKit()});
    view.OnTheme(TestTheme());
    CHECK(view.spec().id == std::string("help.overlay"));  // core's old action id
    CHECK(view.spec().default_keybinding == "alt+h");
    auto component = view.component();
    view.OnShow();
    CHECK(minimal::testing::RenderFrame(component, 100, 24).find("switch agent") != std::string::npos);
    minimal::testing::SendEvent(component, ftxui::Event::Return);
    minimal::testing::SendEvent(component, ftxui::Event::Escape);
    CHECK(host.closed == std::vector<std::string>{"help.overlay", "help.overlay"});
}

TEST_CASE("/help opens the commands overlay only bare; /help <command> stays the server's",
          "[help_view]") {
    FakeHost host;
    help_view::HelpCommand help(&host);
    CHECK_FALSE(help.listed());  // the server lists /help
    CHECK_FALSE(help.Run({"compact"}, "compact"));
    CHECK(host.shown.empty());
    CHECK(help.Run({}, ""));
    help_view::KeymapCommand keymap(&host);
    CHECK(keymap.runs_beside_turn());   // opens at once mid-turn, like /theme
    CHECK(keymap.Run({"ignored"}, "ignored"));
    CHECK(host.shown == std::vector<std::string>{"help.commands", "help.overlay"});
}

TEST_CASE("keymap rows: each group once, whatever the orders say across groups",
          "[help_view][regression]") {
    // `order` is within its group (the SDK's contract): sorted by it alone,
    // interleaved groups repeated their headers.
    std::vector<client::plugins::KeyBindingInfo> bindings = {
        {"a.one", "ctrl+a", "first a", "alpha", 0},
        {"b.one", "ctrl+b", "first b", "beta", 1},
        {"a.two", "ctrl+c", "second a", "alpha", 2},
    };
    const auto rows = BuildKeymapRows(bindings, "");
    REQUIRE(rows.size() == 5);
    CHECK(rows[0].header);
    CHECK(rows[1].id == "a.one");
    CHECK(rows[2].id == "a.two");
    CHECK(rows[3].header);
    CHECK(rows[4].id == "b.one");
}

TEST_CASE("the keymap and commands overlays: Escape clears a typed filter before closing",
          "[help_view][regression]") {
    // The host closes a plugin modal on Escape unless its root wants the
    // key: the menu's "esc: clear filter" never got to clear it.
    FakeHost host;
    host.catalog = {{.name = "compact", .summary = "summarize"}};
    help_view::KeymapView keymap({&host, &host, &minimal_test::CoreWidgetKit()});
    help_view::CommandsView commands({&host, &host, &minimal_test::CoreWidgetKit()});
    for (client::plugins::View* view : {static_cast<client::plugins::View*>(&keymap),
                                        static_cast<client::plugins::View*>(&commands)}) {
        view->OnTheme(TestTheme());
        auto component = view->component();
        view->OnShow();
        minimal::testing::RenderFrame(component, 100, 24);
        const auto* aware = dynamic_cast<const client::EscapeAware*>(component.get());
        REQUIRE(aware != nullptr);
        CHECK_FALSE(aware->WantsEscape());
        minimal::testing::SendEvent(component, ftxui::Event::Character("c"));
        CHECK(aware->WantsEscape());
        minimal::testing::SendEvent(component, ftxui::Event::Escape);   // clears, does not close
        CHECK_FALSE(aware->WantsEscape());
        // A reopen starts with no filter -- already before its first frame,
        // when the host may ask about an Escape.
        minimal::testing::SendEvent(component, ftxui::Event::Character("c"));
        REQUIRE(aware->WantsEscape());
        view->OnShow();
        CHECK_FALSE(aware->WantsEscape());
        minimal::testing::RenderFrame(component, 100, 24);
        CHECK_FALSE(aware->WantsEscape());
    }
    CHECK(host.closed.empty());
}
