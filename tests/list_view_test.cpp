// The ui-kit's list widget (WidgetKit::ListView / ListFinder) over the SDK's
// ListModel: the keys (navigation only when embedded, text in the finder),
// what it declines so the host hands the keyboard back to the prompt, the
// controls (Tab + Space, a filter's own key, a click), and virtualized
// rendering -- only the rows in view are drawn.

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <ftxui/component/event.hpp>
#include <ftxui/component/mouse.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/screen.hpp>

#include "list_view.hpp"
#include "minimal/client/sdk/key_event_parser.hpp"
#include "minimal/client/sdk/list_model.hpp"
#include "minimal/client/sdk/theme.hpp"

using ftxui::Event;
using minimal::client::ColorDepth;
using minimal::client::ListFilter;
using minimal::client::ListFilterKind;
using minimal::client::ListModel;
using minimal::client::ListPage;
using minimal::client::ListPageRequest;
using minimal::client::ListRow;
using minimal::client::Theme;
namespace plugins = minimal::client::plugins;
namespace ui_kit = minimal::client::ui_kit;

namespace {

// Rows from a fixed table, filtered by first letter (a toggle each) and text.
class TableSource final : public minimal::client::ListDataSource {
public:
    std::map<std::string, std::vector<ListRow>> tree;
    std::optional<ListPage> Fetch(const ListPageRequest& request, std::string&) override {
        std::vector<ListRow> rows;
        for (const auto& row : tree[request.parent_id]) {
            if (!request.filter.IsOn(row.id.substr(0, 1))) continue;
            if (row.id.find(request.filter.text) == std::string::npos) continue;
            rows.push_back(row);
        }
        return minimal::client::PageLocally(std::move(rows), request.cursor, request.limit);
    }
};

ListRow Row(std::string id, bool children = false) {
    ListRow row;
    row.id = std::move(id);
    row.has_children = children;
    return row;
}

std::vector<ListFilter> Filters() {
    ListFilter text;
    text.kind = ListFilterKind::Text;
    text.id = "text";
    ListFilter kinds;
    kinds.kind = ListFilterKind::Toggles;
    kinds.id = "kind";
    kinds.label = "show";
    kinds.toggles = {{"a", "alpha", "test.alpha"}, {"b", "beta", "test.beta"}};
    ListFilter scope;
    scope.kind = ListFilterKind::Choice;
    scope.id = "scope";
    scope.label = "scope";
    scope.choices = {{"mine", "mine"}, {"all", "everyone"}};
    scope.action = "test.scope";
    return {kinds, scope, text};
}

// keybindings.json as the host resolved it: the list's defaults plus the
// filters' keys.
class Keys final : public plugins::ActionKeys {
public:
    Keys() {
        for (const auto& action : minimal::client::ListActions()) {
            bound_[action.id] = action.default_key;
        }
        bound_["test.alpha"] = "ctrl+r";
        bound_["test.beta"] = "ctrl+b";
        bound_["test.scope"] = "ctrl+s";
    }
    bool Matches(std::string_view action, const Event& event) const override {
        const auto it = bound_.find(std::string(action));
        if (it == bound_.end()) return false;
        const auto events = minimal::client::ParseKeySpec(it->second);
        return std::find(events.begin(), events.end(), event) != events.end();
    }
    std::string KeyFor(std::string_view action) const override {
        const auto it = bound_.find(std::string(action));
        return it == bound_.end() ? std::string() : it->second;
    }
    std::map<std::string, std::string> bound_;
};

class PanelUi final : public plugins::HostUi {
public:
    int rows = 0;
    void RequestRedraw() override {}
    void ShowView(const std::string&) override {}
    void CloseView(const std::string&) override {}
    void SetPanelVisible(const std::string&, bool) override {}
    void FocusPanel(const std::string&) override {}
    std::vector<plugins::KeyBindingInfo> KeyBindings() const override { return {}; }
    std::vector<minimal::client::CommandCatalogEntry> CommandCatalog() const override { return {}; }
    std::vector<std::string> ThemeNames() const override { return {}; }
    int PanelRows() const override { return rows; }
};

Event Key(const std::string& spec) { return minimal::client::ParseKeySpec(spec).at(0); }

struct Fixture {
    Theme theme = Theme::Parse(R"({"name":"t","colors":{}})", ColorDepth::Truecolor);
    std::shared_ptr<TableSource> source = std::make_shared<TableSource>();
    std::shared_ptr<ListModel> model;
    Keys keys;
    PanelUi ui;
    std::vector<std::string> chosen;
    int finds = 0;
    int closes = 0;
    int rendered = 0;   // render_row calls

    Fixture() {
        source->tree[""] = {Row("a-one", true), Row("a-two"), Row("b-three")};
        source->tree["a-one"] = {Row("a-kid")};
        ListModel::Options options;
        options.filters = Filters();
        model = std::make_shared<ListModel>(source, std::move(options));
    }

    plugins::ListViewSpec Spec() {
        plugins::ListViewSpec spec;
        spec.title = "things";
        spec.empty_message = "(nothing)";
        spec.render_row = [this](const ListRow& row, const plugins::ListRowContext&) {
            ++rendered;
            return ftxui::text(row.id);
        };
        spec.keys = &keys;
        spec.ui = &ui;
        return spec;
    }
    plugins::ListViewCallbacks Callbacks() {
        plugins::ListViewCallbacks callbacks;
        callbacks.on_select = [this](const ListRow& row) { chosen.push_back(row.id); };
        callbacks.on_find = [this] { ++finds; };
        callbacks.on_close = [this] { ++closes; };
        return callbacks;
    }
    ftxui::Component Embedded() {
        return ui_kit::MakeListView(model, Spec(), Callbacks(), theme);
    }
    ftxui::Component Finder() {
        return ui_kit::MakeListFinder(model, Spec(), Callbacks(), theme);
    }
};

std::string Draw(const ftxui::Component& component, int width = 80, int height = 12) {
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width), ftxui::Dimension::Fixed(height));
    ftxui::Render(screen, component->Render());
    std::string text;
    for (int y = 0; y < screen.dimy(); ++y) {
        for (int x = 0; x < screen.dimx(); ++x) {
            const auto& cell = screen.at(x, y);
            text += cell.empty() ? " " : cell;
        }
        text += "\n";
    }
    return text;
}

Event Click(int x, int y) {
    ftxui::Mouse mouse;
    mouse.button = ftxui::Mouse::Left;
    mouse.motion = ftxui::Mouse::Pressed;
    mouse.x = x;
    mouse.y = y;
    return Event::Mouse("", mouse);
}

// The screen row whose text contains `needle` (-1: none).
int RowOf(const std::string& screen, const std::string& needle) {
    int y = 0;
    std::size_t start = 0;
    while (start < screen.size()) {
        const std::size_t end = screen.find('\n', start);
        if (screen.substr(start, end - start).find(needle) != std::string::npos) return y;
        start = end + 1;
        ++y;
    }
    return -1;
}

}  // namespace

TEST_CASE("list view: navigation only -- arrows, fold, Enter, and what it declines",
          "[list_view]") {
    Fixture f;
    auto list = f.Embedded();
    const std::string screen = Draw(list);
    CHECK(screen.find("things") != std::string::npos);
    CHECK(screen.find("❯ ▸ a-one") != std::string::npos);
    CHECK(screen.find("b-three") != std::string::npos);

    CHECK(list->OnEvent(Event::ArrowDown));
    CHECK(f.model->SelectedRow()->id == "a-two");
    CHECK(list->OnEvent(Event::ArrowUp));
    CHECK(list->OnEvent(Event::ArrowRight));   // unfolds, fetching the children
    CHECK(Draw(list).find("a-kid") != std::string::npos);
    CHECK(list->OnEvent(Event::ArrowRight));   // to the first child
    CHECK(f.model->SelectedRow()->id == "a-kid");
    CHECK(list->OnEvent(Event::ArrowLeft));    // to its parent
    CHECK(list->OnEvent(Event::ArrowLeft));    // folds it
    CHECK(Draw(list).find("a-kid") == std::string::npos);
    CHECK(list->OnEvent(Event::Return));
    CHECK(f.chosen == std::vector<std::string>{"a-one"});
    CHECK(list->OnEvent(Event::Character("/")));   // the finder
    CHECK(f.finds == 1);

    // No text field: Escape and a printable key it has no use for are
    // declined -- the host gives the prompt the keyboard and the key.
    CHECK_FALSE(list->OnEvent(Event::Escape));
    CHECK_FALSE(list->OnEvent(Event::Character("x")));
    CHECK_FALSE(list->OnEvent(Event::Character(" ")));   // Space flips only a control
    CHECK(f.model->Filter().text.empty());
}

TEST_CASE("list view: Tab walks the controls, Space flips a chip and opens a drop-down; "
          "a filter's own key works from the rows",
          "[list_view]") {
    Fixture f;
    auto list = f.Embedded();
    Draw(list);
    CHECK(f.model->Filter().IsOn("a"));

    // Controls: alpha, beta, the scope drop-down; then back to the rows.
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Character(" ")));
    CHECK_FALSE(f.model->Filter().IsOn("a"));
    CHECK(Draw(list).find("[ ] alpha") != std::string::npos);
    CHECK(list->OnEvent(Event::Character(" ")));   // and back on
    CHECK(f.model->Filter().IsOn("a"));
    f.model->SelectId("a-two");
    CHECK(list->OnEvent(Event::ArrowRight));   // ← / → walk the controls too
    CHECK(list->OnEvent(Event::ArrowRight));   // the drop-down
    CHECK(list->OnEvent(Event::Character(" ")));
    std::string screen = Draw(list);
    CHECK(screen.find("❯ mine") != std::string::npos);
    CHECK(screen.find("everyone") != std::string::npos);
    CHECK(list->OnEvent(Event::ArrowDown));
    CHECK(list->OnEvent(Event::Return));
    CHECK(f.model->Filter().ChoiceOf("scope") == "all");
    CHECK(Draw(list).find("scope: everyone ▾") != std::string::npos);
    // A printable key on a control: back to the rows, and declined -- the
    // rows have the keys again (on a control, ↓ would only leave it).
    CHECK(f.model->SelectedRow()->id == "a-two");
    CHECK_FALSE(list->OnEvent(Event::Character("q")));
    CHECK(list->OnEvent(Event::ArrowDown));
    CHECK(f.model->SelectedRow()->id == "b-three");
    // Tab past the last control wraps to the rows.
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Tab));   // the rows again
    CHECK(list->OnEvent(Event::ArrowUp));
    CHECK(f.model->SelectedRow()->id == "a-two");

    // One key each, wherever the focus is.
    CHECK(list->OnEvent(Key("ctrl+r")));
    CHECK_FALSE(f.model->Filter().IsOn("a"));
    CHECK(list->OnEvent(Key("ctrl+r")));
    CHECK(f.model->Filter().IsOn("a"));
    CHECK(list->OnEvent(Key("ctrl+s")));
    CHECK(f.model->Filter().ChoiceOf("scope") == "mine");
    // Escape from a control goes back to the rows, not to the prompt.
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Escape));
    CHECK_FALSE(list->OnEvent(Event::Escape));
}

TEST_CASE("list view: keys are the ones keybindings.json binds", "[list_view]") {
    Fixture f;
    f.keys.bound_[std::string(minimal::client::kListDown)] = "j";
    f.keys.bound_[std::string(minimal::client::kListFind)] = "";   // unbound
    auto list = f.Embedded();
    Draw(list);
    CHECK(list->OnEvent(Event::Character("j")));
    CHECK(f.model->SelectedRow()->id == "a-two");
    CHECK_FALSE(list->OnEvent(Event::ArrowDown));   // no longer list.down
    CHECK_FALSE(list->OnEvent(Event::Character("/")));
    CHECK(f.finds == 0);
}

TEST_CASE("list finder: typing filters, Escape clears then closes, the controls a Tab away",
          "[list_view]") {
    Fixture f;
    auto finder = f.Finder();
    std::string screen = Draw(finder, 80, 20);
    CHECK(screen.find("/ type to filter") != std::string::npos);

    // Every printable key is text here, those the list binds included.
    CHECK(finder->OnEvent(Event::Character("t")));
    CHECK(finder->OnEvent(Event::Character("/")));
    CHECK(finder->OnEvent(Event::Character(" ")));
    CHECK(f.model->Filter().text == "t/ ");
    CHECK(f.finds == 0);
    CHECK(finder->OnEvent(Event::Backspace));
    CHECK(finder->OnEvent(Event::Backspace));
    CHECK(f.model->Filter().text == "t");
    screen = Draw(finder, 80, 20);
    CHECK(screen.find("a-two") != std::string::npos);
    CHECK(screen.find("b-three") != std::string::npos);
    CHECK(screen.find("a-one") == std::string::npos);
    // Arrows move the cursor, Enter chooses.
    CHECK(finder->OnEvent(Event::ArrowDown));
    CHECK(f.model->SelectedRow()->id == "b-three");
    CHECK(finder->OnEvent(Event::ArrowUp));
    // A filter's ctrl key is no text: it flips its chip.
    CHECK(finder->OnEvent(Key("ctrl+b")));
    CHECK_FALSE(f.model->Filter().IsOn("b"));
    CHECK(finder->OnEvent(Event::Return));
    CHECK(f.chosen == std::vector<std::string>{"a-two"});

    // Tab to a control: Space flips it; typing goes back to the text.
    CHECK(finder->OnEvent(Event::Tab));
    CHECK(finder->OnEvent(Event::Character(" ")));
    CHECK_FALSE(f.model->Filter().IsOn("a"));
    CHECK(finder->OnEvent(Event::Character("w")));
    CHECK(f.model->Filter().text == "tw");

    // ctrl+u kills the line; Escape on text clears it, then closes.
    CHECK(finder->OnEvent(Event::Character("\x15")));
    CHECK(f.model->Filter().text.empty());
    CHECK(finder->OnEvent(Event::Character("z")));
    // The modal host asks before it takes Escape to close the window: the
    // finder wants it while it has text to clear.
    const auto* aware = dynamic_cast<const minimal::client::EscapeAware*>(finder.get());
    REQUIRE(aware != nullptr);
    CHECK(aware->WantsEscape());
    CHECK(finder->OnEvent(Event::Escape));
    CHECK(f.model->Filter().text.empty());
    CHECK_FALSE(aware->WantsEscape());
    CHECK(f.closes == 0);
    CHECK(finder->OnEvent(Event::Escape));
    CHECK(f.closes == 1);
}

TEST_CASE("list view: virtualized -- only the rows in view are drawn, sized to the panel",
          "[list_view]") {
    Fixture f;
    f.source->tree[""].clear();
    for (int i = 0; i < 500; ++i) f.source->tree[""].push_back(Row("a" + std::to_string(i)));
    f.ui.rows = 6;   // the header takes one
    auto list = f.Embedded();
    f.rendered = 0;
    std::string screen = Draw(list, 80, 20);
    CHECK(f.rendered == 5);
    CHECK(screen.find("a4") != std::string::npos);
    CHECK(screen.find("a5 ") == std::string::npos);
    // Down to the last row of the first page: still five drawn, the window
    // moved with the cursor.
    for (int i = 0; i < 49; ++i) list->OnEvent(Event::ArrowDown);
    f.rendered = 0;
    screen = Draw(list, 80, 20);
    CHECK(f.rendered == 5);
    CHECK(screen.find("❯ a49") != std::string::npos);
    CHECK(screen.find("a44") == std::string::npos);
    // The first page's "more" is just below the window: stepping onto it
    // fetches the next page and goes on into it.
    list->OnEvent(Event::ArrowDown);
    CHECK(f.model->SelectedRow()->id == "a50");
    f.rendered = 0;
    screen = Draw(list, 80, 20);
    CHECK(f.rendered == 5);
    CHECK(screen.find("❯ a50") != std::string::npos);
    // Without a panel height: the kit's default number of rows.
    f.ui.rows = 0;
    f.rendered = 0;
    Draw(list, 80, 30);
    CHECK(f.rendered == 10);
}

TEST_CASE("list view: a click flips a chip, moves the cursor, and a second one chooses",
          "[list_view]") {
    Fixture f;
    auto list = f.Embedded();
    std::string screen = Draw(list);
    const int header = RowOf(screen, "[x] beta");
    REQUIRE(header >= 0);
    // The header is ASCII up to the chip: its byte offset is its column.
    const std::size_t at = screen.find("[x] beta");
    const std::size_t line_start = screen.rfind('\n', at) + 1;
    const auto beta_x = static_cast<int>(at - line_start);
    CHECK(list->OnEvent(Click(beta_x + 1, header)));
    CHECK_FALSE(f.model->Filter().IsOn("b"));

    screen = Draw(list);
    const int two = RowOf(screen, "a-two");
    REQUIRE(two >= 0);
    CHECK(list->OnEvent(Click(10, two)));
    CHECK(f.model->SelectedRow()->id == "a-two");
    CHECK(f.chosen.empty());
    Draw(list);
    CHECK(list->OnEvent(Click(10, two)));
    CHECK(f.chosen == std::vector<std::string>{"a-two"});
    // The fold glyph of a row with children opens it.
    screen = Draw(list);
    const int one = RowOf(screen, "a-one");
    CHECK(list->OnEvent(Click(2, one)));
    CHECK(Draw(list).find("a-kid") != std::string::npos);
}

TEST_CASE("list view: without a key resolver, the list.* defaults answer", "[list_view]") {
    Fixture f;
    auto spec = f.Spec();
    spec.keys = nullptr;
    auto list = ui_kit::MakeListView(f.model, std::move(spec), f.Callbacks(), f.theme);
    Draw(list);
    CHECK(list->OnEvent(Event::ArrowDown));
    CHECK(f.model->SelectedRow()->id == "a-two");
    CHECK(list->OnEvent(Event::Tab));
    CHECK(list->OnEvent(Event::Character(" ")));
    CHECK_FALSE(f.model->Filter().IsOn("a"));
    // A filter's own key comes from the view's declarations: none here.
    CHECK_FALSE(list->OnEvent(Key("ctrl+b")));
}

TEST_CASE("list view: a click opens a drop-down and another picks from it", "[list_view]") {
    Fixture f;
    auto list = f.Embedded();
    std::string screen = Draw(list);
    const std::size_t at = screen.find("mine ▾");
    REQUIRE(at != std::string::npos);
    const std::size_t line_start = screen.rfind('\n', at) + 1;
    CHECK(list->OnEvent(Click(static_cast<int>(at - line_start), RowOf(screen, "mine ▾"))));
    screen = Draw(list);
    const int everyone = RowOf(screen, "everyone");
    REQUIRE(everyone >= 0);
    CHECK(list->OnEvent(Click(5, everyone)));
    CHECK(f.model->Filter().ChoiceOf("scope") == "all");
}

TEST_CASE("list view: a compact header -- short labels ticked or not, a drop-down by its choice",
          "[list_view]") {
    Fixture f;
    auto spec = f.Spec();
    spec.compact_header = true;
    // The second toggle has a short label of its own; the first its label.
    auto filters = Filters();
    filters[0].toggles[1].short_label = "β";
    ListModel::Options options;
    options.filters = std::move(filters);
    f.model = std::make_shared<ListModel>(f.source, std::move(options));
    auto list = ui_kit::MakeListView(f.model, spec, f.Callbacks(), f.theme);
    std::string screen = Draw(list, 30);
    CHECK(screen.find(" ✓alpha ✓β mine▾") != std::string::npos);
    CHECK(screen.find("things") == std::string::npos);   // no title in a narrow column
    CHECK(screen.find("show:") == std::string::npos);

    // Off: no tick (not color alone). The finder's text is said too.
    REQUIRE(list->OnEvent(Key("ctrl+b")));
    f.model->SetText("a");
    screen = Draw(list, 30);
    CHECK(screen.find(" ✓alpha ·β mine▾ /a") != std::string::npos);
    // A click on a chip still flips it (the first, from column 1).
    const int y = RowOf(screen, "✓alpha");
    REQUIRE(y >= 0);
    REQUIRE(list->OnEvent(Click(2, y)));
    CHECK_FALSE(f.model->Filter().IsOn("a"));
}

namespace {

// The column `needle` starts at on its screen row (ASCII up to it).
int ColumnOf(const std::string& screen, const std::string& needle) {
    const std::size_t at = screen.find(needle);
    if (at == std::string::npos) return -1;
    return static_cast<int>(at - (screen.rfind('\n', at) + 1));
}

}  // namespace

TEST_CASE("list view: a click on a chip closes an open drop-down; its own chip closes it",
          "[list_view][regression]") {
    Fixture f;
    auto list = f.Embedded();
    std::string screen = Draw(list);
    const int header = RowOf(screen, "mine ▾");
    REQUIRE(header >= 0);
    const int scope_x = ColumnOf(screen, "mine ▾");
    const int beta_x = ColumnOf(screen, "[x] beta");
    REQUIRE(beta_x >= 0);
    CHECK(list->OnEvent(Click(scope_x, header)));
    REQUIRE(Draw(list).find("everyone") != std::string::npos);   // open

    // Another chip: it flips, and the drop-down closes -- left open, it kept
    // every key that followed.
    CHECK(list->OnEvent(Click(beta_x + 1, header)));
    CHECK_FALSE(f.model->Filter().IsOn("b"));
    CHECK(Draw(list).find("everyone") == std::string::npos);
    CHECK(list->OnEvent(Event::Escape));   // the chip's focus back to the rows
    CHECK(list->OnEvent(Event::ArrowDown));
    CHECK(f.model->SelectedRow()->id == "a-two");

    // The drop-down's own chip again: closed, nothing picked.
    CHECK(list->OnEvent(Click(scope_x, header)));
    REQUIRE(Draw(list).find("everyone") != std::string::npos);
    CHECK(list->OnEvent(Click(scope_x, header)));
    CHECK(Draw(list).find("everyone") == std::string::npos);
    CHECK(f.model->Filter().ChoiceOf("scope") == "mine");
}

TEST_CASE("list view: a printable list key works with a header control focused",
          "[list_view][regression]") {
    Fixture f;
    auto list = f.Embedded();
    Draw(list);
    CHECK(list->OnEvent(Event::Tab));                // a control
    CHECK(list->OnEvent(Event::Character("/")));     // list.find, not the prompt's
    CHECK(f.finds == 1);
    CHECK_FALSE(list->OnEvent(Event::Character("q")));   // unbound: still declined
}

TEST_CASE("list view: a one-row panel's undrawn header takes no click at (0,0)",
          "[list_view][regression]") {
    Fixture f;
    f.ui.rows = 1;
    auto list = f.Embedded();
    Draw(list);
    list->OnEvent(Click(0, 0));
    CHECK(f.model->Filter().IsOn("a"));   // control 0 (alpha) was not flipped
}

TEST_CASE("list view: a two-row panel draws its header and a row, no status line",
          "[list_view][regression]") {
    Fixture f;
    f.ui.rows = 2;
    auto spec = f.Spec();
    spec.status_line = [] { return std::string("STATUS"); };
    auto list = ui_kit::MakeListView(f.model, std::move(spec), f.Callbacks(), f.theme);
    const std::string screen = Draw(list);
    CHECK(screen.find("STATUS") == std::string::npos);
    CHECK(screen.find("a-one") != std::string::npos);
    f.ui.rows = 3;
    CHECK(Draw(list).find("STATUS") != std::string::npos);
}
